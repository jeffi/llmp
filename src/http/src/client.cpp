// Pooled keep-alive HTTP/1.1 client (http.md §2 <llmp/http/client.hpp>).
//
// Pool (llmp-spec §4.4 L2, §8): keep-alive connections per (host,port) up to
// Config::max_conns. A checked-out fd belongs to exactly one thread; connect,
// read, write and close all happen OUTSIDE L2, and L2 is never held across a
// blocking call. Mid-stream failure ⇒ the fd is closed by its owner and never
// returned. probe()/probe_post() ride DEDICATED connections (no L2, no pool)
// with the entire transaction bounded by Config::probe_timeout (§8), which is
// the "unpooled path" the spec names.
//
// Timeouts (§8): connect = Config::connect_timeout (DNS included); non-stream
// read = Config::nonstream_read_timeout for the REQUEST path only; stream
// reads are untimed (upstream --sse-ping-interval is the liveness signal) but
// check `cancel_flag` every 100 ms poll slice; probes are bounded end-to-end.
#include <llmp/http/client.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <netdb.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <llmp/http/framing.hpp>
#include <llmp/util/log.hpp>
#include <llmp/util/signal.hpp>
#include <llmp/util/time.hpp>

#include "internal.hpp"
#include "net.hpp"

namespace llmp::http {
namespace {

constexpr char kModule[] = "http";
constexpr std::size_t kReadScratch = 64 * 1024;
constexpr std::size_t kMaxHeadBytes = 128U * 1024;  // backend heads are small
constexpr std::size_t kMaxClientBody = 512ULL << 20;  // defensive: 512 MiB
constexpr util::Duration kDnsTtl{60000};             // §8: 60 s address cache

// §9 grace: a process stop must NOT truncate work already in flight —
// llmp-spec §9 waits in-flight up to 30 s; the force path is this deadline
// plus Server::drain's forced socket shutdown at the SAME window (keep the
// two constants in sync). Stop therefore arms a one-shot force deadline on
// first observation; waits abort only once the grace has elapsed.
constexpr long long kDrainGraceUs = 30LL * 1000 * 1000;

inline long long steady_us() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Every client wait is stop-interruptible — after the §9 drain grace above.
const net::AbortFn& stop_abort() {
  static const net::AbortFn fn = [] {
    if (!util::stop_requested().load(std::memory_order_relaxed)) return false;
    static std::atomic<long long> force_at_us{0};
    long long force_at = force_at_us.load(std::memory_order_relaxed);
    const long long now = steady_us();
    if (force_at == 0) {
      long long expected = 0;
      force_at_us.compare_exchange_strong(expected, now + kDrainGraceUs,
                                          std::memory_order_relaxed);
      force_at = force_at_us.load(std::memory_order_relaxed);
    }
    return now >= force_at;
  };
  return fn;
}

// Absolute-deadline helper: `total` == indefinite() → no deadline (streaming).
class Budget {
 public:
  explicit Budget(Duration total)
      : indefinite_(util::is_indefinite(total)),
        deadline_(util::now() + (util::is_indefinite(total) ? Duration{0} : total)) {}
  Duration left() const {
    if (indefinite_) return util::indefinite();
    const auto left = std::chrono::duration_cast<Duration>(deadline_ - util::now());
    return left.count() > 0 ? left : Duration{0};
  }
  bool expired() const { return !indefinite_ && left().count() <= 0; }

 private:
  bool indefinite_;
  TimePoint deadline_;
};

// One request's wire bytes: request line + headers (llmp-owned framing) + body.
std::string build_head(Method method, std::string_view path, const Headers& headers,
                       const std::string& host_authority, bool keep_alive,
                       bool body_possible, std::uint64_t body_len) {
  Headers out = headers;
  out.erase("Connection");
  out.erase("Transfer-Encoding");  // llmp frames its own requests
  out.erase("Content-Length");     // the length is llmp's to declare, always
  if (!out.contains("Host") && !host_authority.empty())
    out.add("Host", host_authority);
  if (body_possible) {
    // A POST declares its length even when empty (§8: llmp never sends
    // chunked request bodies, so Content-Length is authoritative).
    std::string len;
    detail::append_uint(len, body_len);
    out.add("Content-Length", std::move(len));
  }
  out.add("Connection", keep_alive ? "keep-alive" : "close");
  std::string text = serialize_request_line(method, path);
  text += serialize_headers(out);
  text += "\r\n";
  return text;
}

// Parsed response head plus the framing decision (client side of §8).
struct RespHead {
  int status = 0;
  Headers headers;
  bool chunked = false;
  bool have_cl = false;
  std::uint64_t cl = 0;
  bool close_delimited = false;
  bool keep_alive = false;
};

enum class HeadResult { Ok, Timeout, Closed, Malformed, IoError };

bool header_token(const Headers& h, std::string_view name, std::string_view token) {
  for (const auto& f : h.all(name))
    if (detail::token_list_contains(f.second, token)) return true;
  return false;
}

// Reads and parses a response head, then provides the body in one of two
// shapes: all() (buffered) or stream() (chunk-decoded callback per read).
class RespReader {
 public:
  RespReader(int fd, Budget budget, const net::AbortFn& abort)
      : fd_(fd), budget_(budget), abort_(abort) {}

  HeadResult head(RespHead& out) {
    std::vector<std::byte> scratch(kReadScratch);
    std::size_t scan = 0;
    for (;;) {
      const std::size_t hit = buf_.find("\r\n\r\n", scan);
      if (hit != std::string::npos) {
        const std::string block = buf_.substr(0, hit);
        buf_.erase(0, hit + 4);
        return parse_head(block, out);
      }
      scan = buf_.size() > 3 ? buf_.size() - 3 : 0;
      if (buf_.size() > kMaxHeadBytes) return HeadResult::Malformed;
      std::size_t got = 0;
      const net::Io io = net::read_some(fd_, scratch.data(), scratch.size(),
                                        budget_.left(), net::kPollSlice, abort_, &got);
      if (io == net::Io::Timeout) return HeadResult::Timeout;
      if (io == net::Io::PeerClosed) return HeadResult::Closed;
      if (io != net::Io::Ok) return HeadResult::IoError;
      buf_.append(reinterpret_cast<const char*>(scratch.data()), got);
    }
  }

  // Buffered body (post()/probe()). Returns false with *err set on failure.
  bool all(const RespHead& h, Bytes& body, Client::Error* err) {
    std::vector<std::byte> scratch(kReadScratch);
    ChunkDecoder dec;
    // Bytes that arrived in the same socket read as the head ARE body bytes and
    // must go through the same framing as later bytes. buf_ is moved out first
    // so no span can outlive the clear().
    const std::string buffered = std::move(buf_);
    buf_.clear();
    bool terminal_seen = false;
    if (!buffered.empty()) {
      const auto first = detail::span_of(buffered);
      if (h.chunked) {
        std::span<const std::byte> decoded;
        const ChunkDecoder::Result r = dec.feed(first, decoded);
        if (r == ChunkDecoder::Result::Malformed) {
          *err = Client::Error::BadResponse;
          return false;
        }
        push(body, decoded);
        terminal_seen = r == ChunkDecoder::Result::Terminal;
      } else {
        // A fixed-length body must never absorb bytes beyond its declared
        // length; anything left over means the stream is desynchronised.
        std::span<const std::byte> slice = first;
        if (h.have_cl && slice.size() > h.cl) {
          slice = slice.subspan(0, static_cast<std::size_t>(h.cl));
          complete_ = false;
        }
        push(body, slice);
      }
    }
    if (h.chunked) {
      if (terminal_seen) return true;
      for (;;) {
        std::size_t got = 0;
        const net::Io io = net::read_some(fd_, scratch.data(), scratch.size(),
                                          budget_.left(), net::kPollSlice, abort_, &got);
        if (io == net::Io::Timeout) {
          *err = Client::Error::RecvTimeout;
          return false;
        }
        if (io == net::Io::PeerClosed) {
          *err = Client::Error::RecvEof;  // truncated stream: never pooled (§2)
          complete_ = false;
          return false;
        }
        if (io != net::Io::Ok) {
          *err = Client::Error::RecvEof;
          return false;
        }
        std::span<const std::byte> decoded;
        const ChunkDecoder::Result r =
            dec.feed(std::span<const std::byte>(scratch.data(), got), decoded);
        push(body, decoded);
        if (r == ChunkDecoder::Result::Malformed) {
          *err = Client::Error::BadResponse;
          return false;
        }
        if (r == ChunkDecoder::Result::Terminal) return true;
      }
    }
    if (h.have_cl) {
      while (body.size() < h.cl) {
        if (body.size() > kMaxClientBody) {
          *err = Client::Error::BadResponse;
          return false;
        }
        std::size_t got = 0;
        const std::size_t want = body.size() + kReadScratch < h.cl
                                     ? kReadScratch
                                     : static_cast<std::size_t>(h.cl - body.size());
        const net::Io io =
            net::read_some(fd_, scratch.data(), want, budget_.left(), net::kPollSlice,
                           abort_, &got);
        if (io == net::Io::Timeout) {
          *err = Client::Error::RecvTimeout;
          return false;
        }
        if (io != net::Io::Ok) {
          *err = Client::Error::RecvEof;
          complete_ = false;
          return false;
        }
        push(body, std::span<const std::byte>(scratch.data(), got));
      }
      return true;
    }
    // Close-delimited: read until the peer finishes.
    for (;;) {
      std::size_t got = 0;
      const net::Io io = net::read_some(fd_, scratch.data(), scratch.size(),
                                        budget_.left(), net::kPollSlice, abort_, &got);
      if (io == net::Io::Timeout) {
        *err = Client::Error::RecvTimeout;
        return false;
      }
      if (io != net::Io::Ok) {
        if (io == net::Io::Aborted) *err = Client::Error::RecvEof;
        return true;  // EOF: the body ended with the connection
      }
      push(body, std::span<const std::byte>(scratch.data(), got));
      if (body.size() > kMaxClientBody) {
        *err = Client::Error::BadResponse;
        return false;
      }
    }
  }

  // Streaming body: chunk_cb per socket read with unframed, chunk-decoded
  // bytes (§2). cb returning false stops the stream cleanly.
  bool stream(const RespHead& h,
              const std::function<bool(std::span<const std::byte>)>& cb,
              Client::Error* err, bool* cb_stopped) {
    std::vector<std::byte> scratch(kReadScratch);
    ChunkDecoder dec;
    std::uint64_t delivered = 0;
    if (!buf_.empty()) {
      // Same rule as all(): the head read may have carried body bytes; they go
      // through the applicable framing, and buf_ is moved out before clear() so
      // no span into it can survive.
      const std::string buffered = std::move(buf_);
      buf_.clear();
      const auto first = detail::span_of(buffered);
      if (h.chunked) {
        std::span<const std::byte> decoded;
        const ChunkDecoder::Result r = dec.feed(first, decoded);
        if (r == ChunkDecoder::Result::Malformed) {
          *err = Client::Error::BadResponse;
          return false;
        }
        if (!decoded.empty() && !cb(decoded)) {
          *cb_stopped = true;
          return true;
        }
        if (r == ChunkDecoder::Result::Terminal) return true;
      } else {
        std::span<const std::byte> slice = first;
        if (h.have_cl && slice.size() > h.cl) {
          slice = slice.subspan(0, static_cast<std::size_t>(h.cl));
          complete_ = false;  // trailing bytes: the stream cannot be reused
        }
        delivered += slice.size();
        if (!slice.empty() && !cb(slice)) {
          *cb_stopped = true;
          return true;
        }
      }
    }
    for (;;) {
      if (h.have_cl && delivered >= h.cl) return true;
      std::size_t got = 0;
      const std::size_t want =
          h.have_cl && h.cl - delivered < kReadScratch
              ? static_cast<std::size_t>(h.cl - delivered)
              : kReadScratch;
      const net::Io io = net::read_some(fd_, scratch.data(), want, budget_.left(),
                                        net::kPollSlice, abort_, &got);
      if (io == net::Io::Timeout) {
        *err = Client::Error::RecvTimeout;
        return false;
      }
      if (io != net::Io::Ok) {
        if (h.have_cl || h.chunked) {
          *err = Client::Error::RecvEof;
          complete_ = false;
          return false;
        }
        return true;  // close-delimited stream ended
      }
      std::span<const std::byte> data(scratch.data(), got);
      delivered += got;
      if (h.chunked) {
        std::span<const std::byte> decoded;
        const ChunkDecoder::Result r = dec.feed(data, decoded);
        if (r == ChunkDecoder::Result::Malformed) {
          *err = Client::Error::BadResponse;
          return false;
        }
        if (!decoded.empty() && !cb(decoded)) {
          *cb_stopped = true;
          return true;
        }
        if (r == ChunkDecoder::Result::Terminal) return true;
      } else if (!data.empty() && !cb(data)) {
        *cb_stopped = true;
        return true;
      }
    }
  }

  // True when the framing ended cleanly, so the connection may be pooled.
  bool clean_end() const { return complete_; }

 private:
  static void push(Bytes& body, std::span<const std::byte> more) {
    body.insert(body.end(), more.begin(), more.end());
  }

  HeadResult parse_head(std::string_view block, RespHead& out) {
    const std::size_t line_end = block.find("\r\n");
    const std::string_view line1 = line_end == std::string::npos
                                       ? block
                                       : block.substr(0, line_end);
    const auto status = parse_status_line(line1);
    if (!status.has_value()) return HeadResult::Malformed;
    const std::string_view fields =
        line_end == std::string::npos ? std::string_view() : block.substr(line_end + 2);
    const auto parsed = parse_header_block(fields);
    if (!parsed.has_value()) return HeadResult::Malformed;
    out.status = status->first;
    for (const auto& f : *parsed) out.headers.add(f.first, f.second);
    const bool http10 = line1.compare(0, 8, "HTTP/1.0") == 0;
    const auto te = out.headers.get("Transfer-Encoding");
    out.chunked = te.has_value() && detail::token_list_contains(*te, "chunked");
    const auto cl = out.headers.get("Content-Length");
    out.have_cl =
        cl.has_value() && detail::parse_uint(detail::trim_ows(*cl), out.cl);
    const bool close_token = header_token(out.headers, "Connection", "close");
    // RFC 9110 §9.6.1: 1.1 keeps alive unless told otherwise; a 1.0 peer must
    // ask for it explicitly.
    out.keep_alive = http10 ? header_token(out.headers, "Connection", "keep-alive")
                            : !close_token;
    out.close_delimited =
        !out.chunked && !out.have_cl && out.status != 204 && out.status != 304;
    if (out.close_delimited) out.keep_alive = false;
    if (close_token) out.keep_alive = false;
    return HeadResult::Ok;
  }

  int fd_;
  Budget budget_;
  const net::AbortFn& abort_;
  std::string buf_;
  bool complete_ = true;   // false once a read truncated the framing
};

// Copy out under L2, close outside it (§4.4: no fd op while holding L2).
void close_all(std::vector<int>& fds) {
  for (const int fd : fds) ::close(fd);
}

}  // namespace

// ------------------------------------------------------------------ pool ----
Client::Client(Config cfg) : cfg_(std::move(cfg)) {}

Client::~Client() {
  // Deterministic cleanup: no fd outlives the Client (§4.4 "no thread/fd
  // leak"). Copy out under L2, close outside it.
  std::vector<int> to_close;
  {
    std::lock_guard<std::mutex> lock(pool_mtx_);
    for (const auto& c : idle_) to_close.push_back(c.fd);
    idle_.clear();
  }
  close_all(to_close);
}

bool Client::acquire(int* fd_out, bool* needs_connect, Error* err) {
  std::lock_guard<std::mutex> lock(pool_mtx_);  // L2: bookkeeping only
  if (!idle_.empty()) {
    *fd_out = idle_.back().fd;
    idle_.pop_back();
    ++busy_;
    *needs_connect = false;
    return true;
  }
  // max_conns == 0 means "no pool cap" (defensive; app wiring passes slots+2).
  if (cfg_.max_conns != 0 && busy_ >= cfg_.max_conns) {
    *err = Error::TooManyConns;
    return false;
  }
  ++busy_;  // reserved now; the dial itself happens outside L2
  *fd_out = -1;
  *needs_connect = true;
  return true;
}

void Client::release(int fd, bool reusable) {
  std::vector<int> to_close;
  {
    std::lock_guard<std::mutex> lock(pool_mtx_);
    if (busy_ > 0) --busy_;
    if (fd >= 0) {
      // §4.4: a mid-stream failure never returns to the pool; and during
      // shutdown nothing is parked, so no fd survives stop().
      if (reusable && !util::stop_requested().load(std::memory_order_relaxed)) {
        idle_.push_back(IdleConn{fd, util::now()});
      } else {
        to_close.push_back(fd);
      }
    }
  }
  close_all(to_close);  // fd ops happen outside L2
}

bool Client::cached_addr(void* storage, std::size_t* len) {
  std::lock_guard<std::mutex> lock(pool_mtx_);
  if (!dns_valid_ || dns_bytes_.empty() || dns_bytes_.size() > *len) return false;
  if (util::now() - dns_at_ > kDnsTtl) return false;  // §8: 60 s cache
  std::memcpy(storage, dns_bytes_.data(), dns_bytes_.size());
  *len = dns_bytes_.size();
  return true;
}

void Client::remember_addr(const void* storage, std::size_t len, TimePoint at) {
  std::lock_guard<std::mutex> lock(pool_mtx_);
  dns_bytes_.assign(static_cast<const char*>(storage), len);
  dns_at_ = at;
  dns_valid_ = true;
}

bool Client::dial(int* fd_out, Duration connect_budget, Error* err) {
  *fd_out = -1;
  std::string host = cfg_.host;
  // §8: https is rejected at config level (util); typed here as well so an
  // adapter that builds a Client directly cannot silently send cleartext.
  if (detail::starts_with_ic(host, "https://")) {
    *err = Error::TlsUnsupported;
    return false;
  }
  if (detail::starts_with_ic(host, "http://")) host = host.substr(7);
  const std::size_t slash = host.find('/');
  if (slash != std::string::npos) host = host.substr(0, slash);

  sockaddr_storage addr{};
  std::size_t len = sizeof addr;
  if (!cached_addr(&addr, &len)) {
    // getaddrinfo on the calling (worker/poller) thread, never main (§8).
    std::string gai_err;
    socklen_t slen = 0;
    if (!net::resolve_preferring_ipv4(host, cfg_.port, &addr, &slen, gai_err)) {
      *err = Error::ConnectDns;
      util::log(util::LogLevel::Warn, kModule, "resolve " + host + ": " + gai_err);
      return false;
    }
    len = slen;
    remember_addr(&addr, len, util::now());
  }
  const auto* sa = static_cast<const sockaddr*>(static_cast<const void*>(&addr));
  const net::Connect c =
      net::connect_tcp(*sa, static_cast<socklen_t>(len), connect_budget, fd_out);
  if (c != net::Connect::Ok) {
    *err = c == net::Connect::Timeout ? Error::ConnectTimeout
         : c == net::Connect::Refused ? Error::ConnectRefused
                                      : Error::ConnectRefused;
    return false;
  }
  return true;
}

size_t Client::busy_conns() const {
  std::lock_guard<std::mutex> lock(pool_mtx_);
  return busy_;
}

void Client::reap_idle(TimePoint now) {
  if (util::is_indefinite(cfg_.idle_reap)) return;
  std::vector<int> to_close;
  {
    std::lock_guard<std::mutex> lock(pool_mtx_);
    std::size_t out = 0;
    for (std::size_t i = 0; i < idle_.size(); ++i) {
      const auto age = std::chrono::duration_cast<Duration>(now - idle_[i].since);
      if (age >= cfg_.idle_reap) {
        to_close.push_back(idle_[i].fd);
      } else {
        if (out != i) idle_[out] = idle_[i];
        ++out;
      }
    }
    idle_.resize(out);
  }
  close_all(to_close);  // §4.4: no fd op under L2
}

// ----------------------------------------------------------- transactions ---
std::variant<Response, Client::Error> Client::request(Method method,
                                                      std::string_view path,
                                                      const Headers& headers,
                                                      std::span<const std::byte> body,
                                                      Duration read_timeout,
                                                      bool pooled) {
  // §8 keep-alive race: same one-shot transparent reconnect as post_stream —
  // only on a POOLED connection reused from the idle set, only before the
  // response head. Probes dial fresh and never race.
  for (int attempt = 1;; ++attempt) {
    int fd = -1;
    bool needs_connect = false;
    Error err = Error::ConnectRefused;
    // §8: a probe bounds connect + head + body by probe_timeout, so one budget
    // covers the whole transaction; the pooled request path budgets the connect
    // (connect_timeout) and the read (nonstream_read_timeout) separately.
    Budget txn(pooled ? cfg_.connect_timeout : cfg_.probe_timeout);
    if (pooled) {
      if (!acquire(&fd, &needs_connect, &err)) return err;
    } else {
      needs_connect = true;
    }
    const bool reused = pooled && !needs_connect;
    if (attempt > 1 && reused) {  // force a fresh dial on the retry
      ::close(fd);
      needs_connect = true;
    }
    if (needs_connect && !dial(&fd, txn.left(), &err)) {
      if (pooled) release(-1, false);  // hand the reserved busy slot back
      return err;
    }

    const std::string authority = cfg_.host + ":" + std::to_string(cfg_.port);
    const std::string head =
        build_head(method, path, headers, authority, /*keep_alive=*/pooled,
                   /*body_possible=*/method == Method::Post, body.size());
    bool sent = net::write_all(fd, head.data(), head.size(), net::kWriteTimeout,
                               net::kPollSlice, stop_abort());
    if (sent && !body.empty())
      sent = net::write_all(fd, body, net::kWriteTimeout, net::kPollSlice, stop_abort());
    if (!sent) {
      ::close(fd);
      if (pooled) release(-1, false);
      if (reused && !stop_abort()()) continue;  // keep-alive race → retry fresh
      return Error::SendFailed;
    }

    RespReader reader(fd, pooled ? Budget(read_timeout) : Budget(txn.left()),
                      stop_abort());
    RespHead rh;
    const HeadResult hr = reader.head(rh);
    if (hr != HeadResult::Ok) {
      ::close(fd);
      if (pooled) release(-1, false);
      const Error e = hr == HeadResult::Timeout    ? Error::RecvTimeout
                      : hr == HeadResult::Malformed ? Error::BadResponse
                                                    : Error::RecvEof;
      if (reused && e != Error::RecvTimeout && !stop_abort()()) continue;  // race
      return e;
    }
    Response resp;
    resp.status = rh.status;
    resp.headers = rh.headers;
    if (!reader.all(rh, resp.body, &err)) {
    ::close(fd);
    if (pooled) release(-1, false);
    return err;
  }
  if (pooled) {
    release(fd, rh.keep_alive && reader.clean_end());
  } else {
    ::close(fd);  // probes never pool anything (§8)
  }
  return resp;
  }  // attempt loop (§8 keep-alive race: at most one fresh-dial retry)
}

std::variant<Response, Client::Error> Client::post(std::string_view path,
                                                   const Headers& headers,
                                                   std::span<const std::byte> body) {
  return request(Method::Post, path, headers, body, cfg_.nonstream_read_timeout,
                 /*pooled=*/true);
}

std::variant<Response, Client::Error> Client::probe(std::string_view path,
                                                    const Headers& headers) {
  // DEDICATED connection, GET, entire transaction bounded by probe_timeout.
  return request(Method::Get, path, headers, std::span<const std::byte>{},
                 cfg_.probe_timeout, /*pooled=*/false);
}

std::variant<Response, Client::Error> Client::probe_post(std::string_view path,
                                                         const Headers& headers) {
  // llamacpp §2: control-plane POSTs (action=erase) ride the same dedicated
  // connection rules as probe(); they carry no body (the body-carrying
  // overload below is the M7 probe).
  return request(Method::Post, path, headers, std::span<const std::byte>{},
                 cfg_.probe_timeout, /*pooled=*/false);
}

std::variant<Response, Client::Error> Client::probe_post(
    std::string_view path, const Headers& headers,
    std::span<const std::byte> body) {
  // M7 idle rate probe (§7.1): identical dedicated/bounded doctrine, body on.
  return request(Method::Post, path, headers, body, cfg_.probe_timeout,
                 /*pooled=*/false);
}

std::variant<Client::Stream, Client::Error> Client::post_stream(
    std::string_view path, const Headers& headers, std::span<const std::byte> body,
    HeadCb on_head,
    std::function<bool(std::span<const std::byte>)> chunk_cb,
    const std::atomic<bool>& cancel_flag) {
  // §8: stream reads are untimed; cancel_flag is checked between every
  // 100 ms poll slice. Process stop enters only through the §9 grace
  // (stop_abort above) so SIGTERM lets an in-flight relay finish inside
  // the drain window instead of truncating it (§9 "wait in-flight ≤ 30 s").
  const net::AbortFn abort = [&cancel_flag] {
    return cancel_flag.load(std::memory_order_relaxed) || stop_abort()();
  };
  // §8 keep-alive race: real servers (llama.cpp closes idle conns after its
  // 3 s default) kill pooled connections between our uses. A failure on a
  // REUSED connection BEFORE any response head means the server never
  // processed the request — reconnect once, transparently (invisible to
  // the pipeline; §7.3 backend retry stays for genuine failures).
  std::optional<RespReader> reader;
  RespHead rh;
  int fd = -1;
  for (int attempt = 1;; ++attempt) {
    bool needs_connect = false;
    Error err = Error::ConnectRefused;
    if (!acquire(&fd, &needs_connect, &err)) return err;
    const bool reused = !needs_connect;
    if (attempt > 1 && reused) {  // force a fresh dial on the retry
      ::close(fd);
      needs_connect = true;
    }
    if (needs_connect) {
      Budget connect_budget(cfg_.connect_timeout);
      if (!dial(&fd, connect_budget.left(), &err)) {
        release(-1, false);
        return err;
      }
    }
    const std::string authority = cfg_.host + ":" + std::to_string(cfg_.port);
    const std::string head =
        build_head(Method::Post, path, headers, authority, true, true, body.size());
    bool sent = net::write_all(fd, head.data(), head.size(), net::kWriteTimeout,
                               net::kPollSlice, abort);
    if (sent && !body.empty())
      sent = net::write_all(fd, body, net::kWriteTimeout, net::kPollSlice, abort);
    if (!sent) {
      ::close(fd);
      release(-1, false);
      if (reused && !abort()) continue;  // keep-alive race → retry fresh
      return Error::SendFailed;
    }
    reader.emplace(fd, Budget(util::indefinite()), abort);
    const HeadResult hr = reader->head(rh);
    if (hr == HeadResult::Ok) break;
    ::close(fd);
    reader.reset();
    release(-1, false);  // hand the reserved busy slot back (M5c leak fix)
    if (hr != HeadResult::Timeout && reused && !abort()) continue;  // race
    return hr == HeadResult::Timeout ? Error::RecvTimeout
         : hr == HeadResult::Malformed ? Error::BadResponse
                                       : Error::RecvEof;
  }
  Error err = Error::ConnectRefused;
  Stream stream{Head{rh.status, rh.headers}};
  // §2 (amendment #22): on_head fires EXACTLY ONCE, immediately after the head
  // parses and before any chunk_cb call — the caller owns the stream from here.
  // A mid-stream Error afterwards still returns Error, but the caller already
  // has the head (started relay); nothing here resurrects or withholds it.
  if (on_head) on_head(stream.head);
  bool cb_stopped = false;
  if (!reader->stream(rh, chunk_cb, &err, &cb_stopped)) {
    ::close(fd);  // mid-stream failure: closed by its owner, never pooled (§2)
    release(-1, false);
    return err;
  }
  // A caller-stopped or truncated stream leaves unread bytes on the wire: only
  // a cleanly terminated keep-alive response may be reused.
  release(fd, rh.keep_alive && reader->clean_end() && !cb_stopped);
  return stream;
}

}  // namespace llmp::http

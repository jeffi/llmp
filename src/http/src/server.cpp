// Thread-per-connection HTTP/1.1 server (http.md §2 <llmp/http/server.hpp>).
//
// Threading (llmp-spec §4.2/§4.4): `serve()` runs the accept loop on the
// calling thread (T1); each accepted connection gets one worker thread (T2)
// from a bounded internal pool capped at `max_conns`. Threads are joined,
// never detached: `stop()` wakes the accept loop, which then drains and joins
// every worker inside the §4.4 T2 window. Locking: `conns_mtx_` is L1, a LEAF
// — while held nothing outside this module is called, no fd op is issued (the
// one documented exception is the drain-window force-shutdown, which holds L1
// deliberately so a forced shutdown() cannot race a worker's close()), and no
// log of foreign state happens. No lock is held across any blocking call.
//
// Timeout map (llmp-spec §8):
//   * accept wait      poll slice 500 ms, re-checks stopping() + stop_requested
//   * keep-alive idle  idle_timeout, between requests ONLY — a worker parked
//                      in the handler is not an idle connection (§7.2)
//   * head/body reads  idle_timeout overall, 100 ms stop-check slices
//   * response writes  net::kWriteTimeout overall, 100 ms slices
// SIGPIPE: Server::listen() owns the process-wide SIG_IGN (ownership note in
// net.hpp) and every accepted fd additionally gets the per-socket mask.
#include <llmp/http/server.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <poll.h>
#include <sys/socket.h>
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
constexpr std::size_t kMaxUrlBytes = 8 * 1024;  // llmp-spec §8 → 414
constexpr std::size_t kReadScratch = 64 * 1024;

// Index of the header-terminating blank line ("\r\n\r\n") at or after `from`,
// or npos.
std::size_t find_head_end(const std::string& buf, std::size_t from) {
  return buf.find("\r\n\r\n", from);
}

// An llmp-generated error response: minimal, plain text (http does not depend
// on json, llmp-spec §10), always closes the connection (§8 "drain-or-close":
// llmp closes, which RFC 9110 §10.1.1 allows).
void respond_simple(int fd, int status) {
  Headers h;
  h.add("Date", detail::http_date());
  h.add("Content-Type", "text/plain; charset=utf-8");
  std::string body(detail::reason_phrase(status));
  body.push_back('\n');
  h.add("Content-Length", std::to_string(body.size()));
  h.add("Connection", "close");
  std::string out = serialize_status_line(status, detail::reason_phrase(status));
  out += serialize_headers(h);
  out += "\r\n";
  out += body;
  net::write_all(fd, out.data(), out.size(), net::kWriteTimeout, net::kPollSlice,
                 nullptr);
}

void log_conn(std::string_view msg, const std::string& peer) {
  std::string text(msg);
  text += " from ";
  text += peer;
  util::log(util::LogLevel::Debug, kModule, text);
}

}  // namespace

// ------------------------------------------------------------------ Sink ---
void Server::Sink::set_write_abort(std::function<bool()> abort) {
  write_abort_ = std::move(abort);  // set before the first write: the Sink is
                                    // owned by one worker thread throughout
}

void Server::Sink::write_head(int status, const Headers& h) {
  if (head_written_ || gone_) return;  // first head wins; later calls ignored
  head_written_ = true;

  // Framing rule (http.md §2, llmp-spec §8 relay invariant): the message
  // framing is llmp's own. Body rules:
  //   * HEAD request  → head only, body bytes discarded (RFC 9110 §9.3.2)
  //   * 1xx/204/304   → no body, ever
  //   * head carries Content-Length → raw body bytes, no chunked framing
  //   * otherwise    → llmp applies Transfer-Encoding: chunked
  //   * HTTP/1.0 peer → CL-or-close, never chunked (§8)
  body_allowed_ = !(head_request_ || status < 200 || status == 204 || status == 304);
  std::uint64_t want = 0;
  const std::optional<std::string_view> cl = h.get("Content-Length");
  const bool has_cl =
      cl.has_value() && detail::parse_uint(detail::trim_ows(*cl), want);

  Headers out = h;
  out.erase("Connection");
  out.erase("Transfer-Encoding");
  if (!body_allowed_) {
    out.erase("Content-Length");  // no body to describe (HEAD keeps its CL below)
    if (head_request_ && has_cl) out.add("Content-Length", std::to_string(want));
    chunked_ = false;
    cl_want_ = 0;
  } else if (has_cl) {
    // set(), not add(): the framing decision OWNS this header. A handler that
    // already spelled Content-Length (every write_json_response/respond_error
    // call does) would otherwise get the field twice on the wire — RFC 9110
    // §6.1 treats a repeated Content-Length as invalid, and it was observed
    // duplicated on every GET with a handler-supplied CL (404/405 witnesses).
    out.set("Content-Length", std::to_string(want));
    chunked_ = false;
    cl_want_ = want;
  } else if (http10_) {
    // CL-or-close: without a length the body is closed-delimited (§8).
    chunked_ = false;
    keep_alive_ = false;
    cl_want_ = 0;
  } else {
    out.add("Transfer-Encoding", "chunked");
    chunked_ = true;
    cl_want_ = 0;
  }
  out.add("Connection", keep_alive_ ? "keep-alive" : "close");
  if (!out.contains("Date")) out.add("Date", detail::http_date());

  std::string bytes = serialize_status_line(status, detail::reason_phrase(status));
  bytes += serialize_headers(out);
  bytes += "\r\n";
  if (!net::write_all(fd_, bytes.data(), bytes.size(), net::kWriteTimeout,
                      net::kPollSlice, write_abort_))
    gone_ = true;  // sticky: the peer is gone, or the write was aborted
}

void Server::Sink::write_chunk(std::span<const std::byte> bytes) {
  if (gone_) return;
  if (!head_written_) write_head(200, Headers{});  // defensive: implicit 200
  if (!body_allowed_) return;  // HEAD/204: bytes are discarded (§2)
  bool ok;
  if (chunked_) {
    const std::string framed = encode_chunk(bytes);
    ok = net::write_all(fd_, framed.data(), framed.size(), net::kWriteTimeout,
                        net::kPollSlice, write_abort_);
  } else {
    // Raw body bytes: no framing above the kernel, so every call flushes
    // (http.md §3 "Sink::write_chunk on an SSE response must flush every call").
    ok = net::write_all(fd_, bytes, net::kWriteTimeout, net::kPollSlice,
                        write_abort_);
  }
  if (!ok) {
    gone_ = true;
    keep_alive_ = false;
    return;
  }
  sent_ += bytes.size();
}

void Server::Sink::finish() {
  if (finished_) return;
  finished_ = true;
  if (gone_) return;
  if (!head_written_) write_head(200, Headers{});
  if (chunked_) {
    const std::string last = encode_last_chunk();
    if (!net::write_all(fd_, last.data(), last.size(), net::kWriteTimeout,
                        net::kPollSlice, write_abort_)) {
      gone_ = true;
      keep_alive_ = false;
      return;
    }
  } else if (body_allowed_ && sent_ != cl_want_) {
    // §2: finish() validates bytes-sent == Content-Length. A mismatch would
    // desync a keep-alive peer, so the connection is closed instead.
    broken_ = true;
    keep_alive_ = false;
  }
}

bool Server::Sink::client_gone() const { return gone_; }

bool Server::Sink::probe_hangup() const {
  if (gone_) return true;
  return net::peer_hung_up(fd_);  // non-blocking poll(POLLHUP|POLLERR) + peek
}

// --------------------------------------------------------------- Server ----
bool Server::listen(std::string_view host, uint16_t port, std::string& err) {
  // WHO MASKS SIGPIPE PROCESS-WIDE: the server, here, before any worker thread
  // can exist (http.md §3; ownership note in net.hpp). Clients additionally
  // use SO_NOSIGPIPE/MSG_NOSIGNAL, so they are safe with or without a Server.
  net::ignore_sigpipe_process_wide();
  const int fd = net::listen_any(std::string(host), port, err, &port_);
  if (fd < 0) return false;
  std::lock_guard<std::mutex> lock(conns_mtx_);
  stopping_ = false;  // a fresh listen ends any prior stop state
  listen_fd_ = fd;
  return true;
}

uint16_t Server::port() const {
  std::lock_guard<std::mutex> lock(conns_mtx_);
  return port_;
}

void Server::set_limits(size_t max_header_bytes, size_t max_body_bytes,
                        int max_conns, Duration idle_timeout) {
  // Called from the wiring thread before serve() (llmp-spec §4.4: limits are
  // plain data, not a lock-guarded registry entry).
  max_header_bytes_ = max_header_bytes != 0 ? max_header_bytes : (32U << 10);
  max_body_bytes_ = max_body_bytes != 0 ? max_body_bytes : (64ULL << 20);
  max_conns_ = max_conns > 0 ? max_conns : 1;
  idle_timeout_ = idle_timeout;
}

bool Server::stopping() const {
  std::lock_guard<std::mutex> lock(conns_mtx_);
  return stopping_;
}

void Server::stop() {
  int lfd = -1;
  {
    std::lock_guard<std::mutex> lock(conns_mtx_);  // L1, leaf
    stopping_ = true;
    lfd = listen_fd_;
  }
  conns_cv_.notify_all();
  if (lfd >= 0) ::shutdown(lfd, SHUT_RDWR);  // wake the accept loop (outside L1)
}

int Server::active_conns() const {
  std::lock_guard<std::mutex> lock(conns_mtx_);
  return active_;
}

void Server::close_listen_fd() {
  // L1 guards the fd NUMBER only; close() happens outside the lock (leaf rule).
  // Clearing under L1 makes the operation idempotent: serve()'s exit and
  // ~Server() both call it and exactly one of them closes the socket.
  int lfd = -1;
  {
    std::lock_guard<std::mutex> lock(conns_mtx_);
    lfd = listen_fd_;
    listen_fd_ = -1;
  }
  if (lfd >= 0) ::close(lfd);
}

Server::~Server() {
  // Fallback owner of the listening socket; a stopped server must hold no fds
  // (§8 fd budget, http.md §5).
  close_listen_fd();
}

void Server::reap_finished_locked() {
  // L1 held. Joining an already-exited thread returns immediately.
  std::size_t out = 0;
  for (std::size_t i = 0; i < conns_.size(); ++i) {
    if (conns_[i]->done) {
      if (conns_[i]->th.joinable()) conns_[i]->th.join();
    } else if (out != i) {
      conns_[out] = std::move(conns_[i]);
      ++out;
    } else {
      ++out;
    }
  }
  conns_.resize(out);
}

void Server::admit(int fd, std::shared_ptr<const Handler> handler) {
  const std::string peer = net::peer_string(fd);
  bool over_cap = false;
  {
    std::lock_guard<std::mutex> lock(conns_mtx_);  // L1: count + registry only
    if (stopping_) {
      over_cap = true;  // racing a stop: refuse rather than spawn a doomed thread
    } else if (active_ >= max_conns_) {
      over_cap = true;
    } else {
      auto slot = std::make_unique<ConnSlot>();
      slot->fd = fd;
      ConnSlot* raw = slot.get();
      ++active_;
      conns_.push_back(std::move(slot));
      raw->th = std::thread([this, raw, fd, peer, handler] {
        conn_loop(fd, peer, *handler);  // never throws (it is noexcept)
        std::lock_guard<std::mutex> done_lock(conns_mtx_);
        --active_;
        raw->done = true;  // fd already closed by conn_loop: no force-shutdown
        conns_cv_.notify_all();
      });
      return;
    }
  }
  if (over_cap) {
    // Over cap → immediate 503 with a minimal body (http.md §2). Written on
    // the accept thread: bounded, no thread spawned, L1 not held.
    respond_simple(fd, 503);
    ::close(fd);
  }
}

void Server::drain() {
  // §4.4 T2 join: wait for workers, and after the 30 s window force their
  // sockets shut so a stuck read/write returns. shutdown() is non-blocking and
  // module-internal; it is issued under L1 on purpose, so it cannot race a
  // worker's close() of the same fd (no fd-reuse window).
  const auto deadline = util::now() + Duration{30000};
  bool forced = false;
  for (;;) {
    std::unique_lock<std::mutex> lock(conns_mtx_);
    reap_finished_locked();
    if (conns_.empty()) return;
    if (!forced && util::now() > deadline) {
      forced = true;
      util::log(util::LogLevel::Warn, kModule,
                "drain window elapsed; shutting down live connections");
    }
    if (forced)
      for (const auto& slot : conns_)
        if (!slot->done && slot->fd >= 0) ::shutdown(slot->fd, SHUT_RDWR);
    if (conns_cv_.wait_for(lock, std::chrono::milliseconds(20),
                           [this] {
                             for (const auto& s : conns_)
                               if (s->done) return true;
                             return false;
                           }))
      continue;
    if (forced && util::now() > deadline + Duration{30000}) {
      util::log(util::LogLevel::Error, kModule,
                "connection worker wedged past drain grace; still waiting");
    }
  }
}

void Server::serve(const Handler& handler) {
  auto shared_handler = std::make_shared<const Handler>(handler);
  for (;;) {
    if (stopping() || util::stop_requested().load(std::memory_order_relaxed))
      break;
    int lfd = -1;
    {
      std::lock_guard<std::mutex> lock(conns_mtx_);
      lfd = listen_fd_;
    }
    if (lfd < 0) break;  // listen() was never called
    // Accept wait: 500 ms slices (§3) plus the util wake pipe, so both
    // stop() and SIGINT/SIGTERM wake the loop promptly.
    bool wake_ready = false;
    const net::Wait w = net::wait_readable(
        lfd, util::indefinite(), net::kAcceptSlice,
        [this] { return stopping() || util::stop_requested().load(std::memory_order_relaxed); },
        nullptr, util::wakeup_fd(), &wake_ready);
    if (w == net::Wait::Ready) {
      const int cfd = net::accept_one(lfd);
      if (cfd >= 0) admit(cfd, shared_handler);
      // accept() failures (EMFILE, ECONNABORTED, …) are transient: the poll
      // slice keeps this loop from spinning hot on them.
    } else if (w == net::Wait::Error) {
      break;  // listen socket is gone
    }
    {
      std::lock_guard<std::mutex> lock(conns_mtx_);
      reap_finished_locked();
    }
  }
  // The accept loop is finished with the listening socket: release it before
  // draining so a stopped server immediately gives back its fd (§8 budget) and
  // the port is free for a restart.
  close_listen_fd();
  drain();
}

// ------------------------------------------------- connection worker (T2) ---
namespace {

enum class BodyResult { Ok, TooLarge, Malformed, Io };

// Read the request body into `out`, consuming from `buf` first (bytes that
// arrived with the head) and then from the socket. `extra_bytes` reports bytes
// beyond this request that are still buffered (pipelining → close, §2).
BodyResult read_body(int fd, std::string& buf, std::uint64_t content_length,
                     bool chunked, std::size_t max_body, Duration idle,
                     const net::AbortFn& abort, Bytes& out, bool& extra_bytes) {
  std::vector<std::byte> scratch(kReadScratch);
  if (!chunked) {
    if (content_length > max_body) return BodyResult::TooLarge;
    const std::size_t have =
        static_cast<std::size_t>(content_length) < buf.size()
            ? static_cast<std::size_t>(content_length)
            : buf.size();
    const auto buffered = detail::span_of(std::string_view(buf).substr(0, have));
    out.insert(out.end(), buffered.begin(), buffered.end());
    buf.erase(0, have);
    std::uint64_t need = content_length - have;
    while (need > 0) {
      std::size_t got = 0;
      const std::size_t want = static_cast<std::size_t>(
          need < scratch.size() ? need : scratch.size());
      const net::Io io =
          net::read_some(fd, scratch.data(), want, idle, net::kPollSlice, abort, &got);
      if (io != net::Io::Ok) return BodyResult::Io;
      out.insert(out.end(), scratch.begin(),
                 scratch.begin() + static_cast<std::ptrdiff_t>(got));
      need -= got;
    }
    return BodyResult::Ok;
  }

  // Transfer-Encoding: chunked (http.md §2: extensions parsed+ignored,
  // trailers ignored, zero-length terminator ends the body).
  ChunkDecoder dec;
  bool buffered_fed = false;
  for (;;) {
    std::span<const std::byte> in;
    const bool from_buffer = !buffered_fed;
    if (from_buffer) {
      buffered_fed = true;
      in = detail::span_of(buf);  // body bytes that arrived with the head
    } else {
      std::size_t got = 0;
      const net::Io io = net::read_some(fd, scratch.data(), scratch.size(), idle,
                                        net::kPollSlice, abort, &got);
      if (io != net::Io::Ok) return BodyResult::Io;  // mid-body EOF/timeout
      in = std::span<const std::byte>(scratch.data(), got);
    }
    if (in.empty()) continue;  // nothing buffered; go straight to socket reads
    std::span<const std::byte> decoded;
    const ChunkDecoder::Result r = dec.feed(in, decoded);
    out.insert(out.end(), decoded.begin(), decoded.end());
    if (from_buffer) buf.clear();  // the buffered span was handed to the codec
    if (out.size() > max_body) return BodyResult::TooLarge;  // §8 → 413
    if (r == ChunkDecoder::Result::Malformed) return BodyResult::Malformed;
    if (r == ChunkDecoder::Result::Terminal) {
      // ChunkDecoder::feed reports no consumed-byte count, so bytes that
      // trailed the terminator inside the same feed cannot be counted. Cheap
      // conservative check: anything still buffered, or pending on the socket
      // right now, is another protocol unit → close after responding (§2:
      // pipelining is not supported, unread bytes close the connection).
      if (!buf.empty()) extra_bytes = true;
      pollfd probe{};
      probe.fd = fd;
      probe.events = POLLIN;
      if (::poll(&probe, 1, 0) > 0 && (probe.revents & POLLIN) != 0)
        extra_bytes = true;
      return BodyResult::Ok;
    }
  }
}

bool header_token(const Headers& h, std::string_view name, std::string_view token) {
  for (const auto& f : h.all(name))
    if (detail::token_list_contains(f.second, token)) return true;
  return false;
}

}  // namespace

void Server::conn_loop(int raw_fd, const std::string& peer,
                       const Handler& handler) noexcept {
  const net::FdGuard guard(raw_fd);
  const int fd = raw_fd;
  const net::AbortFn abort = [this] {
    return stopping() || util::stop_requested().load(std::memory_order_relaxed);
  };
  std::string buf;  // bytes read past the end of the current request
  std::vector<std::byte> scratch(kReadScratch);  // one per connection, reused

  for (;;) {
    if (abort()) return;

    // ---- request head, bounded by the keep-alive idle timeout (§8: this
    // timer measures silence BETWEEN requests; a worker inside the handler is
    // not an idle connection, so the idle timeout is not armed there).
    std::size_t head_end = std::string::npos;
    std::size_t scan = 0;
    for (;;) {
      head_end = find_head_end(buf, scan);
      if (head_end != std::string::npos) break;
      scan = buf.size() > 3 ? buf.size() - 3 : 0;
      if (buf.size() > max_header_bytes_) {
        respond_simple(fd, 431);  // header block > limit (§8)
        return;
      }
      std::size_t got = 0;
      const net::Io io = net::read_some(fd, scratch.data(), scratch.size(),
                                        idle_timeout_, net::kPollSlice, abort, &got);
      if (io != net::Io::Ok) {
        if (io == net::Io::Timeout) log_conn("idle timeout", peer);
        return;  // peer closed, aborted, or a socket error: silent close
      }
      buf.append(reinterpret_cast<const char*>(scratch.data()), got);
    }
    const std::string head = buf.substr(0, head_end);
    buf.erase(0, head_end + 4);
    // A complete head that is still over the limit is a 431 too: the read loop
    // only guards against unbounded buffering, this is the actual limit (§8:
    // header block ≤ 32 KiB → 431).
    if (head.size() > max_header_bytes_) {
      respond_simple(fd, 431);
      return;
    }

    // ---- strict request line + header block (shared framing codec, §2)
    const std::size_t line_end = head.find("\r\n");
    const std::string_view line1 =
        line_end == std::string::npos ? std::string_view(head)
                                      : std::string_view(head).substr(0, line_end);
    const std::string_view block =
        line_end == std::string::npos ? std::string_view()
                                      : std::string_view(head).substr(line_end + 2);
    const auto rl = parse_request_line(line1);
    if (!rl.has_value()) {
      log_conn("malformed request line", peer);
      respond_simple(fd, 400);
      return;
    }
    if (rl->target.size() > kMaxUrlBytes) {
      respond_simple(fd, 414);  // URL+query > 8 KiB (§8)
      return;
    }
    const auto fields = parse_header_block(block);
    if (!fields.has_value()) {
      log_conn("malformed header block", peer);
      respond_simple(fd, 400);
      return;
    }

    Request req;
    req.method = rl->method;
    const std::size_t q = rl->target.find('?');
    if (q == std::string::npos) {
      req.path = rl->target;
    } else {
      req.path = rl->target.substr(0, q);
      req.query = rl->target.substr(q + 1);
    }
    for (const auto& f : *fields) req.headers.add(f.first, f.second);
    req.client_addr = peer;
    const bool http10 = rl->version == "HTTP/1.0";

    // ---- body framing plan (validated BEFORE any 100 is sent, §8)
    const auto te = req.headers.get("Transfer-Encoding");
    const auto cl = req.headers.get("Content-Length");
    bool chunked_req = false;
    std::uint64_t content_length = 0;
    if (te.has_value()) {
      if (detail::token_list_contains(*te, "chunked")) {
        if (http10) {
          respond_simple(fd, 400);  // HTTP/1.0 has no chunked bodies
          return;
        }
        if (cl.has_value()) {
          // Both CL and TE on a request is a request-smuggling shape; RFC 9110
          // §6.3 lets a recipient reject it. llmp does, rather than guess.
          respond_simple(fd, 400);
          return;
        }
        chunked_req = true;
      } else {
        respond_simple(fd, 501);  // a transfer-coding llmp does not implement
        return;
      }
    }
    if (cl.has_value()) {
      const auto extra = req.headers.all("Content-Length");
      if (extra.size() > 1) {
        bool agree = true;
        for (const auto& e : extra)
          if (e.second != extra[0].second) agree = false;
        if (!agree) {
          respond_simple(fd, 400);
          return;
        }
      }
      if (!detail::parse_uint(detail::trim_ows(*cl), content_length)) {
        respond_simple(fd, 400);
        return;
      }
      if (content_length > max_body_bytes_) {  // §8: 413, connection closed
        respond_simple(fd, 413);
        return;
      }
    }

    // ---- Expect: 100-continue (§8): send 100 only once the request line and
    // headers validate AND a body is expected; validation failures above have
    // already answered 4xx (llmp closes rather than drains, which RFC 9110
    // §10.1.1 permits). HTTP/1.0 peers get no 1xx (§9.3.4).
    const auto expect = req.headers.get("Expect");
    if (!http10 && expect.has_value() &&
        detail::iequals(detail::trim_ows(*expect), "100-continue")) {
      const bool body_expected = chunked_req || content_length > 0;
      if (body_expected) {
        static const char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
        if (!net::write_all(fd, kContinue, sizeof kContinue - 1, net::kWriteTimeout,
                            net::kPollSlice, abort))
          return;
      }
    }

    // ---- body
    bool extra_bytes = false;
    const BodyResult br = read_body(fd, buf, content_length, chunked_req,
                                    max_body_bytes_, idle_timeout_, abort, req.body,
                                    extra_bytes);
    if (br == BodyResult::TooLarge) {
      respond_simple(fd, 413);  // mid-body 413 closes after responding (§8)
      return;
    }
    if (br == BodyResult::Malformed) {
      respond_simple(fd, 400);
      return;
    }
    if (br == BodyResult::Io) return;
    // Unread bytes left in the buffer after a fixed-length (or bodyless)
    // request mean the peer pipelined another request: not supported → close
    // after responding (§2). The chunked path reports the same via extra_bytes.
    if (!buf.empty()) extra_bytes = true;

    // ---- connection reuse (RFC 9110 §9.6.1 + llmp-spec §8): HTTP/1.1 keeps
    // alive unless `Connection: close`; an HTTP/1.0 peer must ask for it.
    const bool keep_alive =
        http10 ? header_token(req.headers, "Connection", "keep-alive")
               : !header_token(req.headers, "Connection", "close");

    // ---- handler: a throwing handler answers 500 and never kills the
    // process or the connection thread (§2).
    Sink sink(fd, http10, req.method == Method::Head, keep_alive);
    try {
      handler(std::move(req), sink);
    } catch (const std::exception& e) {
      std::string msg = "handler threw: ";
      msg += e.what();
      util::log(util::LogLevel::Error, kModule, msg);
      if (!sink.head_sent()) respond_simple(fd, 500);
      return;
    } catch (...) {
      util::log(util::LogLevel::Error, kModule, "handler threw a foreign exception");
      if (!sink.head_sent()) respond_simple(fd, 500);
      return;
    }
    sink.finish();  // idempotent; also validates Content-Length vs bytes sent

    // ---- keep-alive decision (§2, §8): any unread byte after the request
    // means the peer pipelined (not supported) → close.
    if (extra_bytes || !keep_alive || !sink.reusable()) return;
  }
}

}  // namespace llmp::http

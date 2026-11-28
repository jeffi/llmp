#pragma once
// Shared helpers for tests/http (testkit extension, NOT a test itself).
// Loopback only (00-infra §2), timing only through test::latency (§4).
#include <llmp/test/send_nosignal.hpp>

#include <fcntl.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#else
#include <dirent.h>
#endif

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <llmp/http/client.hpp>
#include <llmp/http/server.hpp>
#include <llmp/test/test.hpp>
#include <llmp/util/time.hpp>

namespace httptest {

using llmp::http::Bytes;
using llmp::http::Headers;
using llmp::http::Request;
using llmp::http::Response;
using llmp::http::Server;
using llmp::util::Duration;

inline Bytes bytes_of(std::string_view text) {
  Bytes out(text.size());
  for (std::size_t i = 0; i < text.size(); ++i)
    out[i] = static_cast<std::byte>(static_cast<unsigned char>(text[i]));
  return out;
}

inline std::string string_of(const Bytes& bytes) {
  std::string out(bytes.size(), '\0');
  for (std::size_t i = 0; i < bytes.size(); ++i)
    out[i] = static_cast<char>(bytes[i]);
  return out;
}

inline std::span<const std::byte> span_of(std::string_view text) {
  return {reinterpret_cast<const std::byte*>(text.data()), text.size()};  // NOLINT
}

// A minimal raw TCP client for protocol-level assertions (malformed requests,
// pipelining, 100-continue, HTTP/1.0) where using llmp's own Client would bias
// the test.
class RawConn {
 public:
  explicit RawConn(uint16_t port, Duration timeout = Duration{5000}) {
    // Writing to a socket the peer has closed must not kill the test process
    // (llmp itself masks SIGPIPE in Server::listen / SO_NOSIGPIPE / MSG_NOSIGNAL).
    std::signal(SIGPIPE, SIG_IGN);
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
      last_errno_ = errno;
      ::close(fd_);
      fd_ = -1;
      return;
    }
    timeout_ = timeout;
    ok_ = true;
  }
  ~RawConn() {
    if (fd_ >= 0) ::close(fd_);
  }
  RawConn(const RawConn&) = delete;
  RawConn& operator=(const RawConn&) = delete;
  RawConn(RawConn&& o) noexcept
      : fd_(o.fd_), ok_(o.ok_), last_errno_(o.last_errno_), timeout_(o.timeout_) {
    o.fd_ = -1;
    o.ok_ = false;
  }
  RawConn& operator=(RawConn&& o) noexcept {
    if (this != &o) {
      if (fd_ >= 0) ::close(fd_);
      fd_ = o.fd_;
      ok_ = o.ok_;
      last_errno_ = o.last_errno_;
      timeout_ = o.timeout_;
      o.fd_ = -1;
      o.ok_ = false;
    }
    return *this;
  }

  bool ok() const { return ok_; }
  int last_errno() const { return last_errno_; }
  void set_timeout(Duration t) { timeout_ = t; }

  bool send(std::string_view data) {
    std::size_t done = 0;
    while (done < data.size()) {
      const ssize_t n = ::send(fd_, data.data() + done, data.size() - done,
                               LLMP_SEND_NOSIGNAL);
      if (n > 0) {
        done += static_cast<std::size_t>(n);
        continue;
      }
      if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
        continue;
      last_errno_ = errno;
      return false;
    }
    return true;
  }

  // One read; returns the bytes received ("" on timeout/EOF).
  std::string recv(Duration timeout) {
    pollfd pfd{};
    pfd.fd = fd_;
    pfd.events = POLLIN;
    const int r = ::poll(&pfd, 1, static_cast<int>(timeout.count()));
    if (r <= 0) return {};
    char buf[16384];
    const ssize_t n = ::recv(fd_, buf, sizeof buf, 0);
    if (n <= 0) return {};
    return std::string(buf, static_cast<std::size_t>(n));
  }

  // Read until `needle` appears (or the deadline passes).
  std::string recv_until(std::string_view needle, Duration timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::string got;
    while (std::chrono::steady_clock::now() < deadline) {
      const auto left = std::chrono::duration_cast<Duration>(
          deadline - std::chrono::steady_clock::now());
      const std::string chunk = recv(left.count() > 50 ? Duration{50} : left);
      got += chunk;
      if (got.find(needle) != std::string::npos) return got;
    }
    return got;
  }

  // True when the peer has closed (EOF readable) within `timeout`.
  bool wait_eof(Duration timeout) {
    pollfd pfd{};
    pfd.fd = fd_;
    pfd.events = POLLIN;
    const int r = ::poll(&pfd, 1, static_cast<int>(timeout.count()));
    if (r <= 0) return false;
    if ((pfd.revents & (POLLHUP | POLLERR)) != 0) return true;
    char probe = 0;
    return ::recv(fd_, &probe, 1, MSG_PEEK) == 0;
  }

  // True when readable data is pending right now.
  bool readable_now() const {
    pollfd pfd{};
    pfd.fd = fd_;
    pfd.events = POLLIN;
    return ::poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN) != 0;
  }

  bool peer_open() const {
    // A connected socket with nothing readable and no EOF is still open.
    return ok_ && !readable_now();
  }

  void close() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    ok_ = false;
  }
  int fd() const { return fd_; }

 private:
  int fd_ = -1;
  bool ok_ = false;
  int last_errno_ = 0;
  Duration timeout_{5000};
};

// What an echo server records, so assertions run on the test thread (CHECK*
// inside a worker thread would report into that thread's failure counter).
struct EchoLog {
  std::mutex mtx;
  std::vector<std::string> addrs;      // request.peer per request (conn identity)
  std::vector<std::string> bodies;     // request body per request
  std::vector<std::string> paths;      // request path per request
  std::atomic<int> requests{0};

  std::size_t distinct_conns() {
    std::lock_guard<std::mutex> lock(mtx);
    std::vector<std::string> uniq;
    for (const auto& a : addrs) {
      bool seen = false;
      for (const auto& u : uniq)
        if (u == a) seen = true;
      if (!seen) uniq.push_back(a);
    }
    return uniq.size();
  }
};

// Server harness: listens on 127.0.0.1:0, serves on its own thread, stops and
// joins in the destructor (no thread outlives the object, llmp-spec §4.4).
class TestServer {
 public:
  using Handler = Server::Handler;
  using Sink = Server::Sink;

  explicit TestServer(Handler handler, size_t max_header_bytes = 32U << 10,
                      size_t max_body_bytes = 1U << 20, int max_conns = 16,
                      Duration idle = Duration{30000})
      : handler_(std::move(handler)) {
    srv_.set_limits(max_header_bytes, max_body_bytes, max_conns, idle);
    if (srv_.listen("127.0.0.1", 0, err_)) {
      th_ = std::thread([this] { srv_.serve(handler_); });
      listening_ = true;
    }
  }
  ~TestServer() { stop(); }
  TestServer(const TestServer&) = delete;
  TestServer& operator=(const TestServer&) = delete;

  bool listening() const { return listening_; }
  const std::string& error() const { return err_; }
  uint16_t port() const { return srv_.port(); }
  int active() const { return srv_.active_conns(); }
  Server& srv() { return srv_; }
  void stop() {
    srv_.stop();
    if (th_.joinable()) th_.join();
  }

 private:
  Server srv_;
  Handler handler_;
  std::thread th_;
  std::string err_;
  bool listening_ = false;
};

// Echo: answers 200 with the request body verbatim (Content-Length framing),
// recording what it saw.
inline TestServer::Handler echo_handler(EchoLog* log) {
  return [log](Request&& req, Server::Sink& sink) {
    log->requests.fetch_add(1);
    {
      std::lock_guard<std::mutex> lock(log->mtx);
      log->addrs.push_back(req.client_addr);
      log->bodies.push_back(string_of(req.body));
      log->paths.push_back(req.path);
    }
    Headers h;
    h.add("Content-Type", "application/octet-stream");
    h.add("X-Echo-Path", req.path);
    h.add("Content-Length", std::to_string(req.body.size()));
    sink.write_head(200, h);
    sink.write_chunk(std::span<const std::byte>(req.body.data(), req.body.size()));
  };
}

// Open file descriptors of this process (fd-leak assertions).
inline int open_fd_count() {
  rlimit lim{};
  ::getrlimit(RLIMIT_NOFILE, &lim);
  rlim_t cap = lim.rlim_cur == RLIM_INFINITY ? 4096 : lim.rlim_cur;
  if (cap > 8192) cap = 8192;
  int n = 0;
  for (rlim_t fd = 0; fd < cap; ++fd)
    if (::fcntl(static_cast<int>(fd), F_GETFD) != -1) ++n;
  return n;
}

// Live threads of this process (llmp-spec §4.4: no thread outlives stop()).
// macOS has no /proc, so enumerate Mach threads; Linux reads /proc/self/task.
// Sanitizer note: TSan's runtime spawns an immortal BackgroundThread LAZILY
// (first intercepted thread op) and it never exits. A "<= baseline" reclaim
// assertion is only satisfiable if that thread exists at baseline capture —
// spawn-then-join a dummy thread before sampling (see test_http_soak).
inline int live_thread_count() {
#if defined(__APPLE__)
  thread_array_t acts = nullptr;
  mach_msg_type_number_t count = 0;
  if (::task_threads(::mach_task_self(), &acts, &count) != KERN_SUCCESS) return -1;
  const int n = static_cast<int>(count);
  ::vm_deallocate(::mach_task_self(), reinterpret_cast<vm_address_t>(acts),
                  static_cast<size_t>(count) * sizeof(thread_act_t));
  return n;
#else
  int n = 0;
  if (DIR* d = ::opendir("/proc/self/task")) {
    while (const dirent* e = ::readdir(d))
      if (e->d_name[0] != '.') ++n;
    ::closedir(d);
  }
  return n;
#endif
}

// Sanitizer-safe baseline capture (pairs with the note on
// live_thread_count): spawn+join a dummy thread so any lazily-created
// immortal sanitizer runtime thread exists BEFORE the sample — a "<=
// baseline" reclaim assertion is otherwise unsatisfiable when that thread
// appears mid-test.
inline int baseline_thread_count() {
  std::thread warm{[] { volatile int v = 0; (void)v; }};
  warm.join();
  std::this_thread::sleep_for(llmp::test::latency(100));
  return live_thread_count();
}

// Build a raw request (body framing is the caller's: Content-Length is added
// unless `extra` already declares framing).
inline std::string request_text(std::string_view method, std::string_view path,
                                std::string_view body = {},
                                std::string_view extra = {}, bool http10 = false) {
  std::string out(method);
  out.push_back(' ');
  out.append(path.data(), path.size());
  out += http10 ? " HTTP/1.0\r\n" : " HTTP/1.1\r\n";
  out += "Host: 127.0.0.1\r\n";
  if (!extra.empty()) {
    out.append(extra.data(), extra.size());
    if (!extra.ends_with("\r\n")) out += "\r\n";
  }
  if (!body.empty() && extra.find("Content-Length") == std::string_view::npos &&
      extra.find("Transfer-Encoding") == std::string_view::npos) {
    out += "Content-Length: ";
    out += std::to_string(body.size());
    out += "\r\n";
  }
  out += "\r\n";
  out.append(body.data(), body.size());
  return out;
}

// Lowercase-hex chunk size, written by hand so tests do not depend on the
// library's encoder to produce the bytes they assert about the decoder.
inline std::string hex_size(std::size_t n) {
  static const char* digits = "0123456789abcdef";
  std::string s;
  do {
    s.insert(s.begin(), digits[n & 0xFU]);
    n >>= 4U;
  } while (n != 0U);
  return s;
}

// Chunked-encode a whole payload as a single chunk plus terminator.
inline std::string chunked_body(std::string_view payload) {
  return hex_size(payload.size()) + "\r\n" + std::string(payload) + "\r\n0\r\n\r\n";
}

// Real-time client budgets, slack-scaled (00-infra §4: raw-ms bounds banned).
// The fixed defaults measured host capacity, not correctness: on a loaded
// 2-core runner a >latency(read_timeout) deschedule of even the test's own
// accept thread kills the attempt with RecvTimeout — and the keep-alive-race
// contract deliberately does NOT retry timeouts (the request may have been
// processed), so the transparent-reconnect case surfaced RecvTimeout as an
// error instead of answering (main run 46191454810, Ubuntu). The CLIENT's
// semantics are right; the harness budgets must state "generous for THIS
// host" instead of assuming one.
inline llmp::http::Client::Config client_config(uint16_t port, size_t max_conns = 4,
                                                Duration connect_timeout = Duration{0},
                                                Duration read_timeout = Duration{0},
                                                Duration probe_timeout = Duration{0},
                                                Duration idle_reap = Duration{30000}) {
  auto scaled = [](Duration d, int base_ms) {
    return d.count() > 0 ? d : llmp::test::latency(base_ms);
  };
  llmp::http::Client::Config cfg;
  cfg.host = "127.0.0.1";
  cfg.port = port;
  cfg.max_conns = max_conns;
  cfg.connect_timeout = scaled(connect_timeout, 2000);
  cfg.nonstream_read_timeout = scaled(read_timeout, 5000);
  cfg.probe_timeout = scaled(probe_timeout, 1000);
  cfg.idle_reap = idle_reap;
  return cfg;
}

}  // namespace httptest

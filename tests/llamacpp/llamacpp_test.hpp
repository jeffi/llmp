#pragma once
// Shared harness for tests/llamacpp/test_llamacpp*.cpp (testkit extension,
// NOT a test itself). Builds on mockllama_proc.hpp and adds:
//  - a fake clock (t_at) for everything the spec pins as fake-clock testable
//  - RecSink: recording StatusSink (same shape as tests/core/core_test.hpp)
//  - CannedServer: scripted loopback HTTP server for GOLDEN /slots & friends
//    payloads the live mockllama cannot produce (paused slots, prompt_id,
//    schema drift, garbage, 500 erases) — llamacpp §4 allows "mockllama or a
//    fake Client"; no interface seam exists in http, so the fake is a real
//    socket server the real http::Client::probe talks to.
//  - PollerEnv: Options → BackendRegistry/AffinityIndex/Policy/Router →
//    Clients → Adapters → ModelRegistry → HealthPoller wiring with correct
//    destruction order (reverse declaration: poller first, registry bits last).
#include <llmp/test/send_nosignal.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <llmp/core/affinity.hpp>
#include <llmp/core/backend.hpp>
#include <llmp/core/policy.hpp>
#include <llmp/core/router.hpp>
#include <llmp/llamacpp/adapter.hpp>
#include <llmp/status/events.hpp>
#include <llmp/test/test.hpp>
#include <llmp/util/options.hpp>

#include "mockllama_proc.hpp"

namespace lltest {

using mtest::get_json;
using mtest::make_client;
using mtest::MockProc;
using mtest::ok_response;
using mtest::span_of;
using mtest::string_of;

namespace http = llmp::http;
namespace status = llmp::status;
namespace util = llmp::util;
using llmp::core::BackendId;
using llmp::util::Duration;
using llmp::util::TimePoint;

// ---- fake clock: advance only when told (llamacpp §4 "fake clock") ----------
inline TimePoint t_at(int64_t ms) { return TimePoint(Duration(ms)); }

// ---- recording status sink ----------------------------------------------------
class RecSink : public status::StatusSink {
 public:
  void emit(const status::StatusEvent& e) override { evs.push_back(e); }
  void clear() { evs.clear(); }
  size_t count_alert(std::string_view code) const {
    size_t n = 0;
    for (const auto& e : evs) {
      const auto* a = std::get_if<status::EvAlert>(&e);
      if (a && a->code == code) ++n;
    }
    return n;
  }
  template <class E>
  size_t count() const {
    size_t n = 0;
    for (const auto& e : evs)
      if (std::holds_alternative<E>(e)) ++n;
    return n;
  }
  std::vector<status::StatusEvent> evs;
};

// ---- scripted loopback server --------------------------------------------------
// ASCII-lowercase copy with byte offsets PRESERVED (only A–Z map), so an index
// found in the copy still indexes the original.
inline std::string to_lower(std::string s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return s;
}

class CannedServer {
 public:
  struct Resp {
    int status = 200;
    std::string body;
  };
  using Handler = std::function<Resp(const std::string& method, const std::string& path)>;

  explicit CannedServer(Handler h) : handler_(std::move(h)) {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    socklen_t len = sizeof a;
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 ||
        ::listen(listen_fd_, 16) != 0 ||
        ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    port_ = ntohs(a.sin_port);
    th_ = std::thread([this] { loop(); });
  }
  ~CannedServer() {
    stop_.store(true);
    if (listen_fd_ >= 0) {  // wake the blocked accept()
      int fd = ::socket(AF_INET, SOCK_STREAM, 0);
      sockaddr_in a{};
      a.sin_family = AF_INET;
      a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      a.sin_port = htons(port_);
      if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) {
        char c = 'x';
        ssize_t n = ::send(fd, &c, 1, LLMP_SEND_NOSIGNAL);
        (void)n;
      }
      ::close(fd);
      if (th_.joinable()) th_.join();
      ::close(listen_fd_);
    }
  }
  CannedServer(const CannedServer&) = delete;
  CannedServer& operator=(const CannedServer&) = delete;
  bool started() const { return listen_fd_ >= 0; }
  uint16_t port() const { return port_; }

  std::vector<std::string> request_lines() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return lines_;
  }
  size_t count(std::string_view needle) const {
    std::lock_guard<std::mutex> lk(mtx_);
    size_t n = 0;
    for (const auto& l : lines_)
      if (l.find(needle) != std::string::npos) ++n;
    return n;
  }
  // Bodies of the POSTs that arrived, in arrival order. The request LINE cannot
  // carry the fact a route ladder is about: which DIALECT reached which surface
  // (`prompt`+`n_predict` vs `prompt`+`max_tokens` vs `messages`) is only
  // readable in the body, and a server that answered without reading it would
  // also be a server that could not say what it answered.
  size_t count_body(std::string_view needle) const {
    std::lock_guard<std::mutex> lk(mtx_);
    size_t n = 0;
    for (const auto& b : bodies_)
      if (b.find(needle) != std::string::npos) ++n;
    return n;
  }
  size_t body_count() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return bodies_.size();
  }
  std::string body_of(std::string_view path) const {
    std::lock_guard<std::mutex> lk(mtx_);
    std::string last;
    for (size_t i = 0; i < lines_.size() && i < bodies_.size(); ++i) {
      // "POST /v1/chat/completions HTTP/1.1" — match the path token.
      const std::string& l = lines_[i];
      const size_t sp = l.find(' ');
      const size_t sp2 = sp == std::string::npos ? sp : l.find(' ', sp + 1);
      if (sp == std::string::npos) continue;
      if (l.compare(sp + 1, (sp2 == std::string::npos ? l.size() : sp2) - sp - 1,
                    path.data(), path.size()) == 0)
        last = bodies_[i];
    }
    return last;
  }

 private:
  void loop() {
    while (!stop_.load()) {
      const int cfd = ::accept(listen_fd_, nullptr, nullptr);
      if (cfd < 0) {
        if (errno == EINTR) continue;
        return;
      }
      if (stop_.load()) {
        ::close(cfd);
        return;
      }
      handle(cfd);
      ::close(cfd);
    }
  }

  void handle(int cfd) {
    std::string req;
    char buf[1024];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 65536) {
      const ssize_t n = ::recv(cfd, buf, sizeof buf, 0);
      if (n <= 0) break;
      req.append(buf, static_cast<size_t>(n));
    }
    if (req.empty()) return;  // waker connection, no request
    const size_t eol = req.find("\r\n");
    const std::string line = req.substr(0, eol == std::string::npos ? req.size() : eol);
    std::istringstream is(line);
    std::string method, path;
    is >> method >> path;
    // Read the body a POST carried (Content-Length), so the recorded request is
    // the whole request. Only what the headers announced is waited for: a
    // bodyless GET never blocks here on bytes that will not come.
    std::string body;
    const size_t head_end = req.find("\r\n\r\n");
    if (head_end != std::string::npos) {
      // Content-Length is the only framing a probe-class POST can carry here
      // (http::Client always sends it); matched case-insensitively because
      // header names are, and read from the LOWER-CASED COPY so the offsets
      // still index `req` itself.
      const std::string lowered = to_lower(req);
      size_t want = 0;
      const size_t cl = lowered.find("content-length:");
      if (cl != std::string::npos && cl < head_end)
        want = static_cast<size_t>(std::strtoul(req.c_str() + cl + 15, nullptr, 10));
      body = req.substr(head_end + 4);
      while (body.size() < want && body.size() < (1u << 20)) {
        const ssize_t n = ::recv(cfd, buf, sizeof buf, 0);
        if (n <= 0) break;
        body.append(buf, static_cast<size_t>(n));
      }
      if (body.size() > want) body.resize(want);
    }
    {
      std::lock_guard<std::mutex> lk(mtx_);
      lines_.push_back(line);
      bodies_.push_back(std::move(body));
    }
    const Resp r = handler_(method, path);
    const std::string out =
        "HTTP/1.1 " + std::to_string(r.status) + " Canned\r\n" +
        "Content-Type: application/json\r\nContent-Length: " +
        std::to_string(r.body.size()) + "\r\nConnection: close\r\n\r\n" + r.body;
    size_t off = 0;
    while (off < out.size()) {
      const ssize_t n =
          ::send(cfd, out.data() + off, out.size() - off, LLMP_SEND_NOSIGNAL);
      if (n <= 0) {
        if (n < 0 && errno == EINTR) continue;
        break;
      }
      off += static_cast<size_t>(n);
    }
  }

  Handler handler_;
  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread th_;
  mutable std::mutex mtx_;
  std::vector<std::string> lines_;
  std::vector<std::string> bodies_;  // aligned with lines_ (POST bodies)
};

// Convenience handlers -----------------------------------------------------------
inline CannedServer::Resp json_ok(std::string body) { return {200, std::move(body)}; }

// ---- router + poller wiring ------------------------------------------------------
// n backends "b1".."bn" on 127.0.0.1 with the given ports (ports[i] for b<i+1>).
// ids are 1-based in Options order (backend.hpp NOTE(M3)) — exactly the
// positional identity the HealthPoller relies on (adapter.hpp NOTE(M4)).
struct PollerEnv {
  explicit PollerEnv(const std::vector<uint16_t>& ports,
                     Duration probe_timeout = Duration{2000}) {
    int i = 0;
    for (uint16_t p : ports) {
      util::BackendOpt b;
      b.name = "b" + std::to_string(++i);
      b.host = "127.0.0.1";
      b.port = p;
      opts.backends.push_back(b);
    }
    reg.emplace(opts);
    aff.emplace(llmp::core::AffinityIndex::Config{opts.session_ttl, opts.max_bindings},
                &sink, [](llmp::core::EvictNotice) {});
    pol.emplace(*aff, opts);
    router.emplace(*reg, *aff, *pol, opts, &sink, nullptr);
    for (uint16_t p : ports) {
      clients.push_back(std::make_unique<http::Client>(probe_cfg(p, probe_timeout)));
    }
    for (auto& c : clients) {
      adapters.push_back(
          std::make_unique<llmp::llamacpp::Adapter>(
              BackendId(adapters.size() + 1), *c, &sink));
      ptrs.push_back(adapters.back().get());
    }
  }
  static http::Client::Config probe_cfg(uint16_t port, Duration probe_timeout = Duration{2000}) {
    http::Client::Config cfg;
    cfg.host = "127.0.0.1";
    cfg.port = port;
    cfg.max_conns = 4;
    cfg.connect_timeout = Duration{2000};
    cfg.nonstream_read_timeout = Duration{15000};
    cfg.probe_timeout = probe_timeout;
    cfg.idle_reap = Duration{30000};
    return cfg;
  }
  bool healthy(size_t idx1, TimePoint now) {
    const auto snap = router->snapshot(now);
    return idx1 >= 1 && idx1 <= snap.size() && snap[idx1 - 1].healthy;
  }
  std::string last_error(size_t idx1) {
    auto* b = reg->by_id(BackendId(idx1));
    return b ? b->last_error : std::string();
  }

  // Members destruct in REVERSE order: poller first, then models/ptrs/
  // adapters/clients, Router before the registry bits it references.
  util::Options opts;
  RecSink sink;
  std::optional<llmp::core::BackendRegistry> reg;
  std::optional<llmp::core::AffinityIndex> aff;
  std::optional<llmp::core::StaticWeightPolicy> pol;
  std::optional<llmp::core::Router> router;
  std::vector<std::unique_ptr<http::Client>> clients;
  std::vector<std::unique_ptr<llmp::llamacpp::Adapter>> adapters;
  std::vector<llmp::llamacpp::Adapter*> ptrs;
  llmp::llamacpp::ModelRegistry models;
  std::unique_ptr<llmp::llamacpp::HealthPoller> poller;
};

}  // namespace lltest

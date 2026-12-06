#pragma once
// Shared harness for tests/proxy — hand-built full stack (BackendRegistry,
// AffinityIndex, StaticWeightPolicy, Router, StatusModel, ModelRegistry, one
// http::Client per backend, Pipeline, http::Server) exactly like app wiring
// (app-integration §1.2), serving on an ephemeral loopback port.
//
// Files spawning mockllama need a CUSTOM main calling mtest::resolve_binary
// (argv[0]) before any case runs (mockllama_proc.hpp contract).
//
// Abort discipline (M4 brief): while threads are live or mockllama streams are
// open, never REQUIRE — use the Cleanup RAII (kill mocks → shut env → join
// threads) so a failure can neither orphan children nor unwind past joinable
// std::threads.
#include <llmp/test/send_nosignal.hpp>

#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include <llmp/core/affinity.hpp>
#include <llmp/core/backend.hpp>
#include <llmp/core/policy.hpp>
#include <llmp/core/router.hpp>
#include <llmp/http/client.hpp>
#include <llmp/http/server.hpp>
#include <llmp/http/sse.hpp>
#include <llmp/json/json.hpp>
#include <llmp/proxy/pipeline.hpp>
#include <llmp/status/model.hpp>
#include <llmp/test/test.hpp>
#include <llmp/util/options.hpp>
#include <llmp/util/time.hpp>

#include "../llamacpp/mockllama_proc.hpp"

namespace ptest {

namespace core = llmp::core;
namespace http = llmp::http;
namespace json = llmp::json;
namespace llamacpp = llmp::llamacpp;
namespace proxy = llmp::proxy;
namespace status = llmp::status;
namespace util = llmp::util;

using mtest::chat_body;
using mtest::MockProc;
using mtest::resolve_binary;
using mtest::span_of;
using mtest::string_of;
using llmp::test::latency;
using llmp::test::wait_until;

// --------------------------------------------------------------- ProxyEnv ---
class ProxyEnv {
 public:
  ProxyEnv() = default;
  ~ProxyEnv() { shutdown(); }
  ProxyEnv(const ProxyEnv&) = delete;
  ProxyEnv& operator=(const ProxyEnv&) = delete;

  util::Options& opts() { return opts_; }  // mutate BEFORE start()
  void add_backend(std::string name, uint16_t port, int slots = 1, double speed = 1.0) {
    util::BackendOpt b;
    b.name = std::move(name);
    b.host = "127.0.0.1";
    b.port = port;
    b.slots = slots;
    b.speed = speed;
    opts_.backends.push_back(std::move(b));
  }

  bool start(std::string& err) {
    registry_ = std::make_unique<core::BackendRegistry>(opts_);
    affinity_ = std::make_unique<core::AffinityIndex>(
        core::AffinityIndex::Config{opts_.session_ttl, opts_.max_bindings}, &status_);
    policy_ = std::make_unique<core::StaticWeightPolicy>(*affinity_, opts_);
    router_ = std::make_unique<core::Router>(*registry_, *affinity_, *policy_, opts_,
                                             &status_, nullptr);
    // The app wires gauge providers for §5.3's gauge-owned fields; the
    // harness mirrors that wiring EXACTLY (main.cpp): the L3-guarded
    // Router::snapshot SUPPLIES the backend rows (the event mirror then
    // merges health on top). Never reach into Backend fields here — reading
    // active/warm_holder unguarded races the admit/release writers under
    // L3 (Linux TSan caught precisely that in a raw reg->all() version).
    status_.set_pull_gauges([rt = router_.get(), af = affinity_.get()](
                                status::StatusModel::Snapshot& s) {
      for (const auto& b : rt->snapshot(util::now())) {
        status::StatusModel::BackendSnap* row = nullptr;
        for (auto& e : s.backends)
          if (e.name == b.cfg.name) row = &e;
        if (!row) {
          s.backends.emplace_back();
          row = &s.backends.back();
          row->name = b.cfg.name;
        }
        row->url = "http://" + b.cfg.host + ":" + std::to_string(b.cfg.port);
        row->slots = b.cfg.slots;
        row->active = b.active;
        row->queued = b.queued;
        row->oldest_lease_age_s = b.oldest_lease_age_s;
        if (!b.warm_holder.empty()) row->warm_holder = b.warm_holder;
      }
      s.queue_depth = rt->queued_total();
      s.bindings_total = static_cast<int>(af->size());
    });
    for (const auto& b : opts_.backends) {
      http::Client::Config cc;
      cc.host = b.host;
      cc.port = b.port;
      cc.max_conns = static_cast<size_t>(b.slots) + 2;  // llmp-spec §8
      cc.connect_timeout = opts_.connect_timeout;
      cc.nonstream_read_timeout = util::Duration{15000};  // test-snappy (spec: 600 s)
      cc.probe_timeout = opts_.probe_timeout;
      cc.idle_reap = opts_.idle_conn_reap;
      clients_[b.name] = std::make_unique<http::Client>(cc);
    }
    std::map<std::string, http::Client*> raw;
    for (auto& [name, c] : clients_) raw[name] = c.get();
    proxy::Pipeline::Deps deps{*router_,   *affinity_, *registry_, models_,
                               status_,   opts_,      std::move(raw),
                               stop_requested_, nullptr, nullptr,
                               status::StatsMeta{}};
    pipeline_ = std::make_unique<proxy::Pipeline>(std::move(deps));
    server_.set_limits(32U << 10, opts_.max_body_bytes, opts_.max_clients,
                       opts_.client_idle_timeout);
    if (!server_.listen("127.0.0.1", 0, err)) return false;
    serve_ = std::thread([this] {
      server_.serve([this](http::Request&& r, http::Server::Sink& s) {
        pipeline_->handle(std::move(r), s);
      });
    });
    started_ = true;
    return true;
  }

  // §7.4: Unknown backends are never candidates — tests default to "all
  // healthy" (startup probes succeeded); health-specific tests drive
  // router().on_health themselves afterwards.
  void mark_all_healthy() {
    for (auto* b : registry_->all()) router_->on_health(b->id, true, "", util::now());
  }

  void shutdown() {
    if (!started_) return;
    started_ = false;
    stop_requested_.store(true);
    if (router_) router_->begin_shutdown();  // release queued waiters (§9 drain)
    server_.stop();
    if (serve_.joinable()) serve_.join();
  }

  uint16_t port() const { return server_.port(); }
  bool started() const { return started_; }
  core::Router& router() { return *router_; }
  core::AffinityIndex& affinity() { return *affinity_; }
  core::BackendRegistry& registry() { return *registry_; }
  llamacpp::ModelRegistry& models() { return models_; }
  status::StatusModel& status_model() { return status_; }
  proxy::Pipeline& pipeline() { return *pipeline_; }

  // Event delivery ring (§ status model): flattened facts for golden checks.
  std::vector<status::StatusEvent> events(uint64_t since = 0) const {
    std::vector<status::StatusEvent> out;
    for (const auto& ie : status_.events_since(since)) out.push_back(ie.ev);
    return out;
  }

 private:
  util::Options opts_;
  std::unique_ptr<core::BackendRegistry> registry_;
  std::unique_ptr<core::AffinityIndex> affinity_;
  std::unique_ptr<core::StaticWeightPolicy> policy_;
  std::unique_ptr<core::Router> router_;
  status::StatusModel status_;
  llamacpp::ModelRegistry models_;
  std::map<std::string, std::unique_ptr<http::Client>> clients_;
  std::atomic<bool> stop_requested_{false};
  std::unique_ptr<proxy::Pipeline> pipeline_;
  http::Server server_;
  std::thread serve_;
  bool started_ = false;
};

using ModelRegistry = llmp::llamacpp::ModelRegistry;

// ------------------------------------------------------- cleanup guards ----
// Kill every mock FIRST (open streams hit EOF), then shut the env (queued
// workers get Shutdown-rejects), then join all client threads. Safe on both
// the normal and the REQUIRE-abort unwind path.
struct Cleanup {
  std::vector<MockProc*> mocks;
  ProxyEnv* env = nullptr;
  std::vector<std::thread>* threads = nullptr;
  bool ok = false;
  ~Cleanup() {
    for (auto* m : mocks)
      if (m) m->kill_now();
    if (env) env->shutdown();
    if (threads)
      for (auto& t : *threads)
        if (t.joinable()) t.join();
  }
};

// -------------------------------------------------------- client helpers ----
inline http::Client client_for(uint16_t port, size_t max_conns = 8) {
  http::Client::Config c;
  c.host = "127.0.0.1";
  c.port = port;
  c.max_conns = max_conns;
  c.connect_timeout = util::Duration{2000};
  c.nonstream_read_timeout = util::Duration{20000};
  c.probe_timeout = util::Duration{3000};
  c.idle_reap = util::Duration{30000};
  return http::Client(c);  // guaranteed copy elision (Client is non-movable)
}

struct Resp {
  bool transport_ok = false;
  int status = 0;
  std::string body;
  http::Headers headers;
  http::Client::Error err = http::Client::Error::BadResponse;
};

inline Resp post_json(http::Client& c, std::string_view path, std::string_view body,
                      const http::Headers& h = {}) {
  Resp out;
  auto r = c.post(path, h, span_of(body));
  if (auto* res = std::get_if<http::Response>(&r)) {
    out.transport_ok = true;
    out.status = res->status;
    out.body = string_of(res->body);
    out.headers = res->headers;
  } else {
    out.err = std::get<http::Client::Error>(r);
  }
  return out;
}

inline Resp get_path(http::Client& c, std::string_view path,
                     const http::Headers& h = {}) {
  Resp out;
  auto r = c.probe(path, h);  // dedicated conn; GET (probe surface is GET-only)
  if (auto* res = std::get_if<http::Response>(&r)) {
    out.transport_ok = true;
    out.status = res->status;
    out.body = string_of(res->body);
    out.headers = res->headers;
  } else {
    out.err = std::get<http::Client::Error>(r);
  }
  return out;
}

struct Sse {
  bool transport_ok = false;  // head delivered (on_head fired, #22; or clean Stream)
  bool head_at_receipt = false;  // on_head ran BEFORE the first chunk_cb (#22)
  int status = 0;
  http::Headers headers;
  std::string raw;            // ALL relayed body bytes (verbatim stream)
  std::vector<std::string> events;  // "data:" payloads, [DONE] excluded
  bool done = false;          // saw "data: [DONE]"
  bool aborted = false;       // stopped early via cancel flag
  http::Client::Error err = http::Client::Error::BadResponse;
  std::vector<std::pair<util::TimePoint, size_t>> arrivals;  // per cb-read stamps
};

inline Sse stream_post(http::Client& c, std::string_view path, std::string_view body,
                       const http::Headers& h = {},
                       const std::atomic<bool>* cancel = nullptr) {
  Sse out;
  http::SseObserver obs;
  obs.on_event([&](std::string_view payload) {
    if (payload == "[DONE]") {
      out.done = true;
      return;
    }
    out.events.emplace_back(payload);
  });
  std::atomic<bool> no_cancel{false};
  const std::atomic<bool>& cf = cancel ? *cancel : no_cancel;
  auto r = c.post_stream(
      path, h, span_of(body),
      [&](const http::Client::Head& head) {
        // Amendment #22: the head arrives AT RECEIPT — before any chunk_cb.
        out.head_at_receipt = out.arrivals.empty();
        out.transport_ok = true;  // head in hand: a relay could start
        out.status = head.status;
        out.headers = head.headers;
      },
      [&](std::span<const std::byte> part) {
        out.raw += string_of(http::Bytes(part.begin(), part.end()));
        out.arrivals.emplace_back(util::now(), out.raw.size());
        obs.feed(part);
        return true;
      },
      cf);
  if (auto* s = std::get_if<http::Client::Stream>(&r)) {
    out.transport_ok = true;
    out.status = s->head.status;  // terminal head == the head at receipt
    out.headers = s->head.headers;
  } else {
    out.err = std::get<http::Client::Error>(r);
    // #22: an Error AFTER on_head still means the head was delivered —
    // transport_ok/status/headers stay as recorded at receipt.
  }
  return out;
}

// Parsed JSON from a Resp body (Null on failure).
inline json::Value resp_json(const Resp& r) {
  auto p = json::parse(r.body);
  if (auto* v = std::get_if<json::Value>(&p)) return std::move(*v);
  return json::Value();
}

// Error-body accessors (OpenAI shape: {"error":{"message","type","code"}}).
inline std::string err_type(const Resp& r) {
  return std::string(resp_json(r).at("error").at("type").as_string());
}
inline std::string err_message(const Resp& r) {
  return std::string(resp_json(r).at("error").at("message").as_string());
}

// mockllama /control/state integer field (control-port client).
// WARNING (mockllama §2): /control/state polls COUNT in requests_total —
// every state_int() call itself bumps it by 1. Use deltas against a baseline:
// delta == expected_chats + polls_made_between.
inline int64_t state_int(http::Client& control, std::string_view key) {
  auto j = mtest::get_json(control, "/control/state");
  return j.at(key).as_int(-1);
}

// True when no NEW chat requests hit the mock since `baseline`: the single
// poll this function performs is the only increment expected (§2 counting).
inline bool no_new_backend_requests(http::Client& control, int64_t baseline) {
  return state_int(control, "requests_total") == baseline + 1;
}

inline void release_held(http::Client& control, int64_t n) {
  static_cast<void>(
      mtest::get_json(control, "/control/release?n=" + std::to_string(n)));
}

// Chat body builder with explicit message list: messages = {"role|content", ...}.
inline std::string chat_body_msgs(const std::vector<std::pair<std::string, std::string>>& msgs,
                                  bool stream = false, std::string_view model = "mock-model") {
  std::vector<json::Value> arr;
  for (const auto& [role, content] : msgs) {
    json::Value m = json::Value::object();
    m["role"] = json::Value(role);
    m["content"] = json::Value(content);
    arr.push_back(std::move(m));
  }
  std::string text = "{\"model\":\"" + std::string(model) + "\",\"messages\":[";
  for (size_t i = 0; i < arr.size(); ++i) {
    if (i != 0) text += ',';
    text += json::dump(arr[i]);
  }
  text += "],\"stream\":";
  text += stream ? "true" : "false";
  text += "}";
  return text;
}

// --------------------------------------------------------------- JSON/stats ---

// Parsed JSON from an HTTP GET (host is always loopback here; the parameter
// documents intent at call sites).
inline llmp::json::Value get_json(const std::string& /*host*/, uint16_t port,
                                  const std::string& path) {
  auto client = client_for(port);
  const Resp r = get_path(client, path);
  if (!r.transport_ok || r.status != 200) return {};
  auto p = llmp::json::parse(r.body);
  if (auto* v = std::get_if<llmp::json::Value>(&p)) return std::move(*v);
  return {};
}

// Parsed /stats from the running proxy (`recent` is newest-first per §4).
inline llmp::json::Value stats_json(const ProxyEnv& env) {
  return get_json("127.0.0.1", env.port(), "/stats");
}

// Numeric field of a JSON object, or -1 when absent/non-numeric. Dotted
// paths ("recent.0.status") walk arrays by index.
inline int64_t json_num(const llmp::json::Value& obj, std::string_view path) {
  const llmp::json::Value* v = &obj;
  while (!path.empty()) {
    const size_t dot = path.find('.');
    const auto seg = path.substr(0, dot);
    if (v->is_array()) {
      size_t idx = 0;
      for (char ch : seg) {
        if (ch < '0' || ch > '9') return -1;
        idx = idx * 10 + static_cast<size_t>(ch - '0');
      }
      if (idx >= v->size()) return -1;
      v = &v->at(idx);
    } else {
      v = &v->at(seg);
    }
    path = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
  }
  return v->is_bool() ? (v->as_bool() ? 1 : 0)
                      : (v->is_number() ? static_cast<int64_t>(v->as_double()) : -1);
}

// Sends `request` bytes, waits `hold_ms` (mid-flight), then closes the
// connection WITHOUT reading — the client-hangup repro. Returns false on
// transport failure before the close point.
inline bool raw_send_then_close(uint16_t port, std::string_view request, int hold_ms) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return false;
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
    ::close(fd);
    return false;
  }
  const char* p = request.data();
  size_t left = request.size();
  while (left > 0) {
    const ssize_t w = ::send(fd, p, left, LLMP_SEND_NOSIGNAL);
    if (w <= 0) {
      ::close(fd);
      return false;
    }
    p += static_cast<size_t>(w);
    left -= static_cast<size_t>(w);
  }
  std::this_thread::sleep_for(latency(hold_ms));
  ::close(fd);  // hangup: no response ever read
  return true;
}

// HTTP/1.1 POST text for raw_send_then_close (Connection: close so the
// server would not keep anything alive anyway).
inline std::string raw_post_request(std::string_view path, std::string_view body) {
  return "POST " + std::string(path) + " HTTP/1.1\r\n" +
         "Host: 127.0.0.1\r\nContent-Type: application/json\r\n" +
         "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" +
         std::string(body);
}

// Waits until /stats shows at least `n` recent records (completion records
// land asynchronously), then returns the parsed document.
inline llmp::json::Value wait_stats(const ProxyEnv& env, size_t n) {
  static_cast<void>(wait_until([&] { return stats_json(env)["recent"].size() >= n; },
                               latency(5000)));
  return stats_json(env);
}

// ----------------------------------------------------------- canned SSE ----
// One fixed chunked SSE body on every proxyable POST path; the bytes are
// stable so the relay can be checked for byte-equality.
class CannedSseBackend {
 public:
  explicit CannedSseBackend(std::string body) : body_(std::move(body)) {}
  ~CannedSseBackend() { stop(); }

  bool start() {
    if (!server_.listen("127.0.0.1", 0, err_)) return false;
    th_ = std::thread([this] {
      server_.serve([this](http::Request&&, http::Server::Sink& s) {
        http::Headers h;
        h.add("Content-Type", "text/event-stream");
        h.add("Cache-Control", "no-cache");
        s.write_head(200, h);
        s.write_chunk(span_of(body_));
      });
    });
    return true;
  }
  void stop() {
    server_.stop();
    if (th_.joinable()) th_.join();
  }
  uint16_t port() const { return server_.port(); }
  const std::string& body() const { return body_; }

 private:
  std::string body_;
  http::Server server_;
  std::thread th_;
  std::string err_;
};

// ------------------------------------------------- raw-socket one-shot I/O ---
// Sends exactly `request` bytes, reads until EOF or `idle_ms` silence, returns
// the raw response bytes. Needed for HEAD (the pooled Client surface is
// GET/POST-only) and for byte-level assertions.
inline std::string raw_request(uint16_t port, std::string_view request, int idle_ms = 5000,
                               std::string* transport_err = nullptr) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    if (transport_err) *transport_err = "socket() failed";
    return {};
  }
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {  // NOLINT
    ::close(fd);
    if (transport_err) *transport_err = "connect() failed";
    return {};
  }
  size_t sent = 0;
  while (sent < request.size()) {
    const ssize_t n =
        ::send(fd, request.data() + sent, request.size() - sent, LLMP_SEND_NOSIGNAL);
    if (n <= 0) break;
    sent += static_cast<size_t>(n);
  }
  ::shutdown(fd, SHUT_WR);
  std::string out;
  for (;;) {
    pollfd p{fd, POLLIN, 0};
    const int pr = ::poll(&p, 1, idle_ms);
    if (pr <= 0) break;
    char buf[4096];
    const ssize_t n = ::read(fd, buf, sizeof buf);
    if (n <= 0) break;
    out.append(buf, static_cast<size_t>(n));
  }
  ::close(fd);
  return out;
}

// Split a raw HTTP response into head text + body bytes.
inline std::pair<std::string, std::string> split_http(std::string_view raw) {
  const size_t end = raw.find("\r\n\r\n");
  if (end == std::string_view::npos) return {std::string(raw), std::string()};
  return {std::string(raw.substr(0, end)), std::string(raw.substr(end + 4))};
}

}  // namespace ptest

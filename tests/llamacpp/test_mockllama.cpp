// mockllama self-test: spawns the mockllama binary (built into the same dir)
// and exercises every endpoint through llmp::http::Client on loopback.
// Behavior contract: docs/spec/llmp/modules/app-integration.md §2 + llamacpp
// spec §1. Timing assertions go through llmp::test::latency slack only.
#include <sys/wait.h>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include <llmp/http/client.hpp>
#include <llmp/http/sse.hpp>
#include <llmp/json/json.hpp>
#include <llmp/test/test.hpp>
#include <llmp/util/hash.hpp>
#include <llmp/util/time.hpp>

namespace {

namespace json = llmp::json;
using llmp::http::Bytes;
using llmp::http::Client;
using llmp::http::Headers;
using llmp::http::Response;
using llmp::http::SseObserver;
using Error = Client::Error;
using llmp::util::Duration;

// ------------------------------------------------------------------ binary ---

std::string g_binary;  // resolved in main() before any case runs

void resolve_binary(const char* argv0) {
  if (const char* env = std::getenv("LLMP_MOCKLLAMA"); env && *env) {
    g_binary = env;
    return;
  }
  // Tests and the mockllama binary build into the same build directory.
  std::error_code ec;
  auto dir = std::filesystem::path(argv0).parent_path();
  auto cand = dir / "mockllama";
  if (std::filesystem::exists(cand, ec)) {
    g_binary = cand.string();
    return;
  }
  cand = std::filesystem::current_path(ec) / "mockllama";
  if (std::filesystem::exists(cand, ec)) g_binary = cand.string();
}

// ------------------------------------------------------------ byte helpers ---

std::string string_of(const Bytes& b) {
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());  // NOLINT
}

std::span<const std::byte> span_of(std::string_view s) {
  return {reinterpret_cast<const std::byte*>(s.data()), s.size()};  // NOLINT
}

// ------------------------------------------------------------- subprocess ----

class MockProc {
 public:
  explicit MockProc(const std::vector<std::string>& args) {
    std::vector<std::string> all{g_binary};
    for (const auto& a : args) all.push_back(a);
    int pipefd[2];
    if (::pipe(pipefd) != 0) return;
    const pid_t pid = ::fork();
    if (pid < 0) {
      ::close(pipefd[0]);
      ::close(pipefd[1]);
      return;
    }
    if (pid == 0) {
      ::close(pipefd[0]);
      if (::dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(127);
      ::close(pipefd[1]);
      std::vector<char*> argv;
      for (auto& s : all) argv.push_back(const_cast<char*>(s.c_str()));
      argv.push_back(nullptr);
      ::execv(g_binary.c_str(), argv.data());
      _exit(127);
    }
    ::close(pipefd[1]);
    out_fd_ = pipefd[0];
    pid_ = pid;
    // Readiness: the first stdout line names the bound main port.
    ready_port_ = parse_port(read_line(std::chrono::seconds(10)), "");
    for (const auto& a : args) {
      if (a == "--control-port") {
        control_port_ = parse_port(read_line(std::chrono::seconds(10)), "control");
        break;
      }
    }
  }
  ~MockProc() {
    if (pid_ > 0 && alive()) {
      ::kill(pid_, SIGKILL);
      int st = 0;
      ::waitpid(pid_, &st, 0);
    }
    if (out_fd_ >= 0) ::close(out_fd_);
  }
  MockProc(const MockProc&) = delete;
  MockProc& operator=(const MockProc&) = delete;

  bool started() const { return pid_ > 0; }
  uint16_t port() const { return ready_port_; }
  uint16_t control_port() const { return control_port_; }

  // SIGKILL + reap now (§ integration tests may kill mid-stream). Used by the
  // abort-unwind cleanup below so blocked client threads error out instead of
  // hanging the process.
  void kill_now() {
    if (pid_ > 0 && alive()) {
      ::kill(pid_, SIGKILL);
      int st = 0;
      ::waitpid(pid_, &st, 0);
    }
  }

  bool alive() const {
    if (pid_ <= 0) return false;
    int st = 0;
    const pid_t r = ::waitpid(pid_, &st, WNOHANG);
    if (r == pid_) {
      const_cast<MockProc*>(this)->exited_ = true;
      const_cast<MockProc*>(this)->status_ = st;
      return false;
    }
    return r == 0;
  }

  // SIGTERM → the clean-shutdown path; returns the exit code (-1 on timeout).
  int terminate(int timeout_ms = 10000) {
    if (pid_ <= 0) return -1;
    ::kill(pid_, SIGTERM);
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      if (!alive()) return exited_ ? WEXITSTATUS(status_) : -1;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return -1;
  }

  std::string drain_stdout() {  // whatever remains ("" after EOF)
    std::string out;
    for (;;) {
      pollfd p{out_fd_, POLLIN, 0};
      const int r = ::poll(&p, 1, 50);
      if (r <= 0) return out;
      char buf[512];
      const ssize_t n = ::read(out_fd_, buf, sizeof buf);
      if (n <= 0) return out;
      out.append(buf, static_cast<size_t>(n));
    }
  }

 private:
  std::string read_line(Duration timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::string line;
    while (std::chrono::steady_clock::now() < deadline) {
      const auto left = std::chrono::duration_cast<Duration>(
          deadline - std::chrono::steady_clock::now());
      pollfd p{out_fd_, POLLIN, 0};
      const int pr = ::poll(&p, 1, static_cast<int>(left.count()));
      if (pr < 0) {
        if (errno == EINTR) continue;
        return line;
      }
      if (pr == 0) break;
      char c = 0;
      const ssize_t n = ::read(out_fd_, &c, 1);
      if (n <= 0) break;
      if (c == '\n') return line;
      line.push_back(c);
    }
    return line;
  }

  static uint16_t parse_port(const std::string& line, std::string_view tag) {
    if (line.find(tag) == std::string::npos) return 0;
    const size_t colon = line.rfind(':');
    if (colon == std::string::npos) return 0;
    std::string digits;
    for (size_t i = colon + 1; i < line.size() && isdigit((unsigned char)line[i]); ++i)
      digits.push_back(line[i]);
    return static_cast<uint16_t>(std::atoi(digits.c_str()));
  }

  int out_fd_ = -1;
  pid_t pid_ = -1;
  bool exited_ = false;
  int status_ = 0;
  uint16_t ready_port_ = 0;
  uint16_t control_port_ = 0;
};

// ------------------------------------------------------------------ client ---

Client make_client(uint16_t port, Duration probe_timeout = Duration{2000},
                   size_t max_conns = 4) {
  Client::Config cfg;
  cfg.host = "127.0.0.1";
  cfg.port = port;
  cfg.max_conns = max_conns;
  cfg.connect_timeout = Duration{2000};
  cfg.nonstream_read_timeout = Duration{15000};
  cfg.probe_timeout = probe_timeout;
  cfg.idle_reap = Duration{30000};
  return Client(cfg);
}

const Response* ok_response(std::variant<Response, Error>& r) {
  return std::get_if<Response>(&r);
}

struct StreamResult {
  bool stream_ok = false;             // post_stream returned Stream
  Error err = Error::BadResponse;     // valid when !stream_ok
  int status = 0;
  std::string data_events;            // concatenated "data:" payloads, \n-joined
  int n_events = 0;                   // count of "data:" payloads (excl. [DONE])
  bool done = false;
  std::string raw;                    // all raw bytes seen
  std::string session_header;         // X-LLMP-Session echoed on the head
};

// Runs one streaming POST; collect_cb fires per data event (hold choreography).
StreamResult stream_post(Client& c, std::string_view path, std::string_view body,
                         const Headers& headers = {},
                         const std::function<void(int)>& on_event = {},
                         const std::atomic<bool>* cancel = nullptr) {
  StreamResult out;
  SseObserver obs;
  obs.on_event([&](std::string_view payload) {
    if (payload == "[DONE]") { out.done = true; return; }
    if (!out.data_events.empty()) out.data_events += '\n';
    out.data_events += std::string(payload);
    ++out.n_events;
    if (on_event) on_event(out.n_events);
  });
  std::atomic<bool> no_cancel{false};
  const auto r = c.post_stream(path, headers, span_of(body),
                               [&](std::span<const std::byte> part) {
                                 out.raw += string_of(Bytes(part.begin(), part.end()));
                                 obs.feed(part);
                                 return true;
                               },
                               cancel ? *cancel : no_cancel);
  if (auto* s = std::get_if<Client::Stream>(&r)) {
    out.stream_ok = true;
    out.status = s->head.status;
    if (const auto h = s->head.headers.get("x-llmp-session"))
      out.session_header = std::string(*h);
  } else {
    out.err = std::get<Error>(r);
  }
  return out;
}

std::string chat_body(std::string_view user_text, bool stream) {
  return std::string("{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\",\"content\":\"") +
         std::string(user_text) + "\"}],\"stream\":" + (stream ? "true" : "false") + "}";
}

json::Value post_json(Client& c, std::string_view path, std::string_view body,
                      int* status = nullptr) {
  auto r = c.post(path, Headers{}, span_of(body));
  const Response* res = ok_response(r);
  if (status) *status = res ? res->status : -1;
  if (!res || res->status != 200) return json::Value();
  const auto parsed = llmp::json::parse(string_of(res->body));
  if (const auto* p = std::get_if<llmp::json::Value>(&parsed)) return *p;
  return json::Value();
}

json::Value get_json(Client& c, std::string_view path, int* status = nullptr) {
  auto r = c.probe(path, Headers{});
  const Response* res = ok_response(r);
  if (status) *status = res ? res->status : -1;
  if (!res || res->status != 200) return json::Value();
  const auto parsed = llmp::json::parse(string_of(res->body));
  if (const auto* p = std::get_if<llmp::json::Value>(&parsed)) return *p;
  return json::Value();
}

}  // namespace

// REQUIRES the resolved binary up front: every case spawns it.
static void require_binary() {
  REQUIRE_MSG(!g_binary.empty(), "mockllama binary not found (set LLMP_MOCKLLAMA)");
}

static std::string hex64(uint64_t v) {
  static const char* d = "0123456789abcdef";
  std::string s(16, '0');
  for (int i = 15; i >= 0; --i) { s[static_cast<size_t>(i)] = d[v & 0xFU]; v >>= 4U; }
  return s;
}

static std::string hash_hex(std::string_view s) {
  const llmp::util::Hash2 h = llmp::util::hash2(span_of(s));
  return hex64(h.a) + hex64(h.b);
}

// Extract the concatenated assistant token text from collected data events.
static std::string stream_content(const std::string& data_events, bool chat) {
  std::string out;
  std::istringstream in(data_events);
  std::string line;
  while (std::getline(in, line)) {
    const auto parsed = llmp::json::parse(line);
    const auto* v = std::get_if<llmp::json::Value>(&parsed);
    if (!v || !v->at("choices").is_array()) continue;
    const json::Value& ch = v->at("choices").at(0);
    out += chat ? std::string(ch.at("delta").at("content").as_string())
                : std::string(ch.at("text").as_string());
  }
  return out;
}

// ------------------------------------------------------------- happy paths ---

TEST(mockllama_cli_endpoints_and_state_file) {
  require_binary();
  llmp::test::TempDir td;
  const std::string sf = (td.path() / "state.json").string();
  MockProc m({"--port", "0", "--slots", "2", "--model", "alpha,beta",
              "--speed", "50", "--tokens", "3", "--state-file", sf});
  REQUIRE_MSG(m.started() && m.port() > 0, "spawn/readiness handshake failed");
  auto c = make_client(m.port());

  auto h = c.probe("/health", Headers{});
  const Response* res = ok_response(h);
  REQUIRE_MSG(res != nullptr, "health probe errored");
  CHECK_EQ(res->status, 200);
  CHECK_CONTAINS(string_of(res->body), "\"status\":\"ok\"");

  const json::Value props = get_json(c, "/props");
  CHECK_EQ(props.at("n_ctx").as_int(), 4096);
  CHECK_EQ(props.at("model_path_aliases").size(), std::size_t{2});

  const json::Value models = get_json(c, "/v1/models");
  CHECK_EQ(std::string(models.at("object").as_string()), std::string("list"));
  REQUIRE_MSG(models.at("data").size() == std::size_t{2}, "REQUIRE_EQ mismatch");
  CHECK_EQ(std::string(models.at("data").at(0).at("id").as_string()), std::string("alpha"));
  CHECK_EQ(std::string(models.at("data").at(1).at("id").as_string()), std::string("beta"));

  const json::Value slots = get_json(c, "/slots");
  REQUIRE_MSG(slots.size() == std::size_t{2}, "REQUIRE_EQ mismatch");
  CHECK_EQ(std::string(slots.at(0).at("state").as_string()), std::string("idle"));
  CHECK_EQ(slots.at(0).at("id").as_int(), 0);
  CHECK(slots.at(0).at("cache_prompt").as_bool());

  int status = 0;
  const json::Value done = post_json(c, "/v1/chat/completions", chat_body("hello", false), &status);
  CHECK_EQ(status, 200);
  CHECK_EQ(std::string(done.at("object").as_string()), std::string("chat.completion"));
  CHECK_EQ(std::string(done.at("choices").at(0).at("message").at("content").as_string()),
           std::string("tok0 tok1 tok2 "));
  CHECK_EQ(done.at("usage").at("completion_tokens").as_int(), 3);

  const json::Value st = get_json(c, "/control/state");
  CHECK(st.at("health_probe_count").as_int() >= 1);
  CHECK_EQ(st.at("erase_count").as_int(), 0);

  CHECK_EQ(m.terminate(), 0);  // §2: clean SIGTERM exit + state dump

  std::ifstream f(sf);
  std::stringstream ss;
  ss << f.rdbuf();
  const auto parsed = llmp::json::parse(ss.str());
  const json::Value* s = std::get_if<llmp::json::Value>(&parsed);
  REQUIRE_MSG(s != nullptr, "state file is not valid JSON");
  CHECK(s->at("conns_seen").as_int() >= 2);      // probe conns + pooled POST conn
  CHECK(s->at("requests_total").as_int() >= 5);  // health/props/models/slots/chat/state
  CHECK(s->at("max_concurrent_requests").as_int() >= 1);
  CHECK_EQ(s->at("health_probe_count").as_int(), 1);
  REQUIRE_MSG(s->at("slots").size() == std::size_t{2}, "REQUIRE_EQ mismatch");
  // §2 "per-slot prompt hashes": slot 0 served the chat request.
  CHECK_EQ(std::string(s->at("slots").at(0).at("prompt_hash").as_string()),
           hash_hex("user\nhello\n"));
  CHECK_EQ(std::string(s->at("slots").at(1).at("prompt_hash").as_string()), hash_hex(""));
}

TEST(mockllama_slots_endpoint_and_erase) {
  require_binary();
  MockProc m({"--port", "0", "--slots", "1", "--speed", "1000", "--tokens", "2"});
  REQUIRE(m.started() && m.port() > 0);
  auto c = make_client(m.port());

  int status = 0;
  post_json(c, "/v1/chat/completions", chat_body("abc", false), &status);
  CHECK_EQ(status, 200);
  json::Value slots = get_json(c, "/slots");
  REQUIRE_MSG(slots.size() == std::size_t{1}, "REQUIRE_EQ mismatch");
  CHECK_EQ(slots.at(0).at("n_prompt").as_int(), 9);  // "user\nabc\n"
  CHECK_EQ(slots.at(0).at("n_cache").as_int(), 9);
  CHECK_EQ(slots.at(0).at("n_predict").as_int(), 2);
  CHECK_EQ(std::string(slots.at(0).at("state").as_string()), std::string("idle"));

  auto er = c.probe_post("/slots/0?action=erase", Headers{});
  const Response* res = ok_response(er);
  REQUIRE(res != nullptr);
  CHECK_EQ(res->status, 200);

  slots = get_json(c, "/slots");
  CHECK_EQ(slots.at(0).at("n_prompt").as_int(), 0);
  CHECK_EQ(slots.at(0).at("n_cache").as_int(), 0);

  const json::Value st = get_json(c, "/control/state");
  CHECK_EQ(st.at("erase_count").as_int(), 1);

  auto bad = c.probe_post("/slots/42?action=erase", Headers{});
  const Response* bad_res = ok_response(bad);
  REQUIRE(bad_res != nullptr);
  CHECK_EQ(bad_res->status, 404);  // llamacpp §1: erase needs a real slot
  CHECK_EQ(m.terminate(), 0);
}

TEST(mockllama_chat_stream_pacing) {
  require_binary();
  MockProc m({"--port", "0", "--speed", "40", "--tokens", "10"});
  REQUIRE(m.started() && m.port() > 0);
  auto c = make_client(m.port());

  const auto t0 = std::chrono::steady_clock::now();
  const StreamResult sr = stream_post(c, "/v1/chat/completions", chat_body("x", true));
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t0);

  REQUIRE_MSG(sr.stream_ok, "post_stream errored");
  CHECK_EQ(sr.status, 200);
  CHECK(sr.done);                       // data: [DONE] seen
  CHECK_EQ(sr.n_events, 11);            // 10 token chunks + final stop chunk
  CHECK_EQ(stream_content(sr.data_events, true), std::string("tok0 tok1 tok2 tok3 tok4 "
                                                             "tok5 tok6 tok7 tok8 tok9 "));
  // first chunk carries the assistant role delta (llama.cpp shape)
  const auto first_parsed = llmp::json::parse(
      sr.data_events.substr(0, sr.data_events.find('\n')));
  const json::Value* first = std::get_if<llmp::json::Value>(&first_parsed);
  REQUIRE(first != nullptr);
  CHECK_EQ(std::string(first->at("choices").at(0).at("delta").at("role").as_string()),
           std::string("assistant"));
  // final chunk: finish_reason + usage (derived from --tokens)
  const auto last_parsed = llmp::json::parse(sr.data_events.substr(
      sr.data_events.rfind('\n') + 1));
  const json::Value* last = std::get_if<llmp::json::Value>(&last_parsed);
  REQUIRE(last != nullptr);
  CHECK_EQ(std::string(last->at("choices").at(0).at("finish_reason").as_string()),
           std::string("stop"));
  CHECK_EQ(last->at("usage").at("completion_tokens").as_int(), 10);
  CHECK(last->at("timing_ms").has("prompt_eval_ms"));  // §2 field in response

  // pacing ≈ 10 tokens / 40 tok/s = 250 ms, both bounds with latency slack
  const auto expected = std::chrono::milliseconds(250);
  const auto tol = llmp::test::latency(150);
  CHECK(elapsed >= expected - tol);
  CHECK(elapsed <= expected + tol);
  CHECK_EQ(m.terminate(), 0);
}

TEST(mockllama_first_token_delay) {
  require_binary();
  MockProc m({"--port", "0", "--speed", "2000", "--tokens", "2",
              "--first-token-delay", "300"});
  REQUIRE(m.started() && m.port() > 0);
  auto c = make_client(m.port());
  const auto t0 = std::chrono::steady_clock::now();
  const StreamResult sr = stream_post(c, "/v1/chat/completions", chat_body("x", true));
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t0);
  CHECK(sr.stream_ok);
  CHECK_EQ(sr.n_events, 3);  // 2 tokens + final, paced ~0 ms apart
  const auto expected = std::chrono::milliseconds(300);
  const auto tol = llmp::test::latency(150);
  CHECK(elapsed >= expected - tol);
  CHECK(elapsed <= expected + tol);
  CHECK_EQ(m.terminate(), 0);
}

TEST(mockllama_cache_timing_affinity) {
  require_binary();
  MockProc m({"--port", "0", "--slots", "1", "--speed", "100", "--tokens", "2"});
  REQUIRE(m.started() && m.port() > 0);
  auto c = make_client(m.port());

  // prompt text = "user\naaaa-bbbb\n" (15 chars) → cold: 15/100 s = 150 ms
  json::Value r = post_json(c, "/v1/chat/completions", chat_body("aaaa-bbbb", false));
  REQUIRE(r.is_object());
  CHECK(std::fabs(r.at("timing_ms").at("prompt_eval_ms").as_double() - 150.0) < 1.0);
  CHECK(std::fabs(r.at("timing_ms").at("predicted_ms").as_double() - 20.0) < 1.0);

  // identical prompt → full LCP → zero uncached cost (cache affinity signal)
  r = post_json(c, "/v1/chat/completions", chat_body("aaaa-bbbb", false));
  CHECK_EQ(r.at("timing_ms").at("prompt_eval_ms").as_double(), 0.0);

  // shares "user\naaaa-" (10 chars) → 5 uncached chars → 50 ms
  r = post_json(c, "/v1/chat/completions", chat_body("aaaa-cccc", false));
  CHECK(std::fabs(r.at("timing_ms").at("prompt_eval_ms").as_double() - 50.0) < 1.0);

  const json::Value slots = get_json(c, "/slots");
  CHECK_EQ(slots.at(0).at("n_cache").as_int(), 15);
  CHECK_EQ(m.terminate(), 0);
}

TEST(mockllama_completions_endpoint) {
  require_binary();
  MockProc m({"--port", "0", "--speed", "2000", "--tokens", "2"});
  REQUIRE(m.started() && m.port() > 0);
  auto c = make_client(m.port());

  int status = 0;
  const json::Value r = post_json(
      c, "/v1/completions", "{\"model\":\"mock-model\",\"prompt\":\"hello\"}", &status);
  CHECK_EQ(status, 200);
  CHECK_EQ(std::string(r.at("object").as_string()), std::string("text_completion"));
  CHECK_EQ(std::string(r.at("choices").at(0).at("text").as_string()),
           std::string("tok0 tok1 "));
  CHECK_EQ(r.at("usage").at("prompt_tokens").as_int(), 5);  // coarse: chars

  const StreamResult sr = stream_post(
      c, "/v1/completions",
      "{\"model\":\"mock-model\",\"prompt\":\"hello\",\"stream\":true}");
  CHECK(sr.stream_ok);
  CHECK(sr.done);
  CHECK_EQ(sr.n_events, 3);
  CHECK_EQ(stream_content(sr.data_events, false), std::string("tok0 tok1 "));
  CHECK_EQ(m.terminate(), 0);
}

TEST(mockllama_echo_session) {
  require_binary();
  MockProc m({"--port", "0", "--speed", "2000", "--tokens", "1", "--echo-session"});
  REQUIRE(m.started() && m.port() > 0);
  auto c = make_client(m.port());

  Headers h;
  h.add("X-LLMP-Session", "sess-42");
  auto r = c.post("/v1/chat/completions", h, span_of(chat_body("hi", false)));
  const Response* res = ok_response(r);
  REQUIRE(res != nullptr);
  CHECK_EQ(res->status, 200);
  const std::string echoed(res->headers.get("x-llmp-session").value_or(""));
  CHECK_EQ(echoed, std::string("sess-42"));

  const StreamResult sr =
      stream_post(c, "/v1/chat/completions", chat_body("hi", true), h);
  CHECK_EQ(sr.session_header, std::string("sess-42"));

  // without the request header, nothing is echoed
  auto r2 = c.post("/v1/chat/completions", Headers{}, span_of(chat_body("hi", false)));
  const Response* res2 = ok_response(r2);
  REQUIRE(res2 != nullptr);
  CHECK_FALSE(res2->headers.contains("x-llmp-session"));
  CHECK_EQ(m.terminate(), 0);
}

TEST(mockllama_routing_errors) {
  require_binary();
  MockProc m({"--port", "0"});
  REQUIRE(m.started() && m.port() > 0);
  auto c = make_client(m.port());

  auto g = c.probe("/v1/chat/completions", Headers{});  // GET on POST-only route
  const Response* res = ok_response(g);
  REQUIRE(res != nullptr);
  CHECK_EQ(res->status, 405);
  CHECK_EQ(std::string(res->headers.get("allow").value_or("")), std::string("POST"));

  auto p = c.probe_post("/v1/models", Headers{});  // POST on GET-only route
  res = ok_response(p);
  REQUIRE(res != nullptr);
  CHECK_EQ(res->status, 405);
  CHECK_EQ(std::string(res->headers.get("allow").value_or("")), std::string("GET, HEAD"));

  auto n = c.probe("/nope", Headers{});
  res = ok_response(n);
  REQUIRE(res != nullptr);
  CHECK_EQ(res->status, 404);

  auto b = c.post("/v1/chat/completions", Headers{}, span_of("{oops"));
  res = ok_response(b);
  REQUIRE(res != nullptr);
  CHECK_EQ(res->status, 400);
  CHECK_EQ(m.terminate(), 0);
}

// -------------------------------------------------------------- fail modes ---

TEST(mockllama_fail_health) {
  require_binary();
  MockProc m({"--port", "0", "--fail-health"});
  REQUIRE(m.started() && m.port() > 0);
  auto c = make_client(m.port());

  auto h = c.probe("/health", Headers{});
  const Response* res = ok_response(h);
  REQUIRE_MSG(res != nullptr, "fail-health must still answer /health");
  CHECK_EQ(res->status, 503);  // llamacpp §1: 503 + "Loading model" while not ready
  CHECK_CONTAINS(string_of(res->body), "Loading model");

  // other endpoints stay up (only health lies)
  auto m2 = c.probe("/v1/models", Headers{});
  const Response* models = ok_response(m2);
  REQUIRE(models != nullptr);
  CHECK_EQ(models->status, 200);
  CHECK_EQ(m.terminate(), 0);
}

TEST(mockllama_fail_connect) {
  require_binary();
  MockProc m({"--port", "0", "--fail-connect"});
  REQUIRE_MSG(m.started() && m.port() > 0, "fail-connect must still report its port");
  auto c = make_client(m.port());
  auto r = c.probe("/health", Headers{});
  const Error* err = std::get_if<Error>(&r);
  REQUIRE_MSG(err != nullptr, "fail-connect: connection should not complete");
  CHECK_EQ(*err, Error::ConnectRefused);
  CHECK_EQ(m.terminate(), 0);  // the mock itself still shuts down cleanly
}

TEST(mockllama_fail_hang) {
  require_binary();
  MockProc m({"--port", "0", "--fail-hang"});
  REQUIRE(m.started() && m.port() > 0);
  auto c = make_client(m.port(), Duration{400});  // probe_timeout-style bound
  const auto t0 = std::chrono::steady_clock::now();
  auto r = c.probe("/health", Headers{});  // conn accepted, NEVER answered
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t0);
  const Error* err = std::get_if<Error>(&r);
  REQUIRE_MSG(err != nullptr, "fail-hang: request must not complete");
  CHECK_EQ(*err, Error::RecvTimeout);
  CHECK(elapsed <= llmp::test::latency(1500));  // bounded by the probe timeout
  // wedged-but-alive: SIGTERM still exits cleanly (parked handlers release)
  CHECK_EQ(m.terminate(), 0);
}

TEST(mockllama_no_slots_endpoint) {
  require_binary();
  MockProc m({"--port", "0", "--no-slots-endpoint"});
  REQUIRE(m.started() && m.port() > 0);
  auto c = make_client(m.port());

  auto s = c.probe("/slots", Headers{});
  const Response* res = ok_response(s);
  REQUIRE(res != nullptr);
  CHECK_EQ(res->status, 501);  // llamacpp §1: --slots disabled → 501

  auto e = c.probe_post("/slots/0?action=erase", Headers{});
  res = ok_response(e);
  REQUIRE(res != nullptr);
  CHECK_EQ(res->status, 501);

  auto h = c.probe("/health", Headers{});  // health unaffected
  res = ok_response(h);
  REQUIRE(res != nullptr);
  CHECK_EQ(res->status, 200);
  CHECK_EQ(m.terminate(), 0);
}

TEST(mockllama_fail_after_stream_drop) {
  require_binary();
  MockProc m({"--port", "0", "--speed", "2000", "--tokens", "20", "--fail-after", "3"});
  REQUIRE(m.started() && m.port() > 0);
  auto c = make_client(m.port());

  const StreamResult sr = stream_post(c, "/v1/chat/completions", chat_body("x", true));
  CHECK_FALSE(sr.stream_ok);              // mid-stream EOF, not a clean end
  CHECK_EQ(sr.err, Error::RecvEof);
  CHECK_FALSE(sr.done);                   // [DONE] never arrived
  CHECK_EQ(sr.n_events, 3);               // dropped after N events (§2)
  CHECK_CONTAINS(sr.raw, "tok1");         // the first events did stream out

  // mock survives its own drop and serves on
  auto h = c.probe("/health", Headers{});
  const Response* res = ok_response(h);
  REQUIRE(res != nullptr);
  CHECK_EQ(res->status, 200);
  CHECK_EQ(m.terminate(), 0);
}

// ------------------------------------------------------------------- hold ----

// Reads one integer field from /control/state (0 when the probe/parsed fails).
static int64_t state_int(Client& mc, std::string_view field) {
  const json::Value st = get_json(mc, "/control/state");
  return st.at(field).as_int();
}

// Joins the worker threads on every exit path: a REQUIRE throw must NOT
// unwind past joinable threads (that would std::terminate — no reaping, an
// orphaned mockllama). On the abort path it SIGKILLs the mock FIRST so the
// blocked streams hit EOF and the joins return promptly. Declared after the
// threads (destroyed before them, while MockProc m — declared first,
// destroyed last — is still unreaped, hence the explicit kill).
struct ThreadCleanup {
  MockProc& proc;
  std::thread& a;
  std::thread& b;
  bool ok = false;
  ~ThreadCleanup() {
    if (!ok) proc.kill_now();
    if (a.joinable()) a.join();
    if (b.joinable()) b.join();
  }
};

TEST(mockllama_hold_release_choreography) {
  require_binary();
  MockProc m({"--port", "0", "--slots", "1", "--hold", "--control-port", "0",
              "--speed", "2000", "--tokens", "4"});
  REQUIRE(m.started() && m.port() > 0);
  REQUIRE_MSG(m.control_port() > 0, "control-port handshake missing");
  auto mc = make_client(m.control_port());
  auto c1 = make_client(m.port(), Duration{5000}, 2);
  auto c2 = make_client(m.port(), Duration{5000}, 2);

  std::atomic<bool> done1{false}, done2{false};
  std::atomic<int> events1{0};
  StreamResult sr1, sr2;
  std::thread th1;
  std::thread th2;
  ThreadCleanup cleanup{m, th1, th2};

  // Serialize arrival so "release the oldest" is unambiguous: req1 must be
  // parked (slot occupied) BEFORE req2 connects, else a spawn race could let
  // req2 hold the slot and release?n=1 would complete the wrong request.
  th1 = std::thread([&] {
    sr1 = stream_post(c1, "/v1/chat/completions", chat_body("one", true), {},
                      [&](int) { events1.fetch_add(1); });
    done1.store(true);
  });
  REQUIRE(llmp::test::wait_until([&] { return state_int(mc, "held_requests") == 1; },
                                 llmp::test::latency(4000)));
  th2 = std::thread([&] {
    sr2 = stream_post(c2, "/v1/chat/completions", chat_body("two", true));
    done2.store(true);
  });
  // req2 queues behind req1: held == 1 (in flight, occupying its slot),
  // queued == 1 (never served).
  REQUIRE(llmp::test::wait_until(
      [&] {
        return state_int(mc, "held_requests") == 1 && state_int(mc, "queued_requests") == 1;
      },
      llmp::test::latency(4000)));
  std::this_thread::sleep_for(llmp::test::latency(200));
  CHECK_FALSE(done1.load());  // --hold: never completes on its own
  CHECK_FALSE(done2.load());
  CHECK_EQ(events1.load(), 0);  // no tokens before release
  const json::Value held_state = get_json(mc, "/control/state");
  CHECK_EQ(held_state.at("active_requests").as_int(), 1);  // slot busy, queue parked

  // release the oldest held request (req1) → full stream to the wire
  json::Value rel = get_json(mc, "/control/release?n=1");
  CHECK_EQ(rel.at("released").as_int(), 1);
  REQUIRE(llmp::test::wait_until([&] { return done1.load(); }, llmp::test::latency(5000)));
  REQUIRE(sr1.stream_ok);
  CHECK(sr1.done);
  CHECK_EQ(sr1.n_events, 5);  // 4 tokens + final
  CHECK_EQ(stream_content(sr1.data_events, true), std::string("tok0 tok1 tok2 tok3 "));
  CHECK_FALSE(done2.load());  // req2 is still queued, nothing of it served yet

  // req2 then takes the slot and holds in turn
  REQUIRE(llmp::test::wait_until(
      [&] {
        return state_int(mc, "held_requests") == 1 && state_int(mc, "queued_requests") == 0;
      },
      llmp::test::latency(4000)));
  rel = get_json(mc, "/control/release?n=all");
  CHECK_EQ(rel.at("released").as_int(), 1);
  REQUIRE(llmp::test::wait_until([&] { return done2.load(); }, llmp::test::latency(5000)));
  th1.join();
  th2.join();
  CHECK(sr2.stream_ok);
  CHECK(sr2.done);
  CHECK_EQ(sr2.n_events, 5);
  CHECK_EQ(stream_content(sr2.data_events, true), std::string("tok0 tok1 tok2 tok3 "));

  // §2: max_concurrent_requests — slots were never exceeded
  const json::Value st = get_json(mc, "/control/state");
  CHECK_EQ(st.at("max_concurrent_requests").as_int(), 1);
  CHECK_EQ(m.terminate(), 0);
  cleanup.ok = true;
}

// Custom main (not TEST_MAIN): cases need argv[0] to locate the binary.
int main(int argc, char** argv) {
  resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

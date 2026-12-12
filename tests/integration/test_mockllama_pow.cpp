// tests/integration — test_mockllama_pow (M7 tooling, decision #39): the
// mockllama extensions the measured-tier integration suites stand on, driven
// DIRECTLY (no llmp in this suite — these are tooling contracts, not routing
// claims):
//   * --load-curve pow:<a1>:<kstar>:<a2> bends ONLY reported timings by the
//     same piecewise law llmp fits at --tune=measured — pinned at k=1
//     (nominal) and at k=2 (knot side), where k is held honestly by a paced
//     stream occupying a second slot;
//   * --load-curve reciprocal keeps the v0.4 identity form bit-exact (÷k);
//   * --metrics-count-load accrues totals.output_tokens / totals.decode_ms
//     from simulated decodes with the VENDOR's per-slot accounting: each
//     generation adds its own reported decode window, so Δout ÷ Δdecode is a
//     per-slot rate (the O2 semantics, llmp-spec §7.1);
//   * POST /completion answers the legacy shape the Adapter probe reads
//     (timings object, n_predict override, stopped/content), and rejects
//     non-POST / streaming / garbage;
//   * without the flag the static v0.4 metrics replay is byte-identical;
//   * malformed --load-curve values fail at parse (exit 2 = usage path).
// Ports are kernel-assigned (--port 0) like every other integration fleet.
#include <cmath>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <llmp/json/json.hpp>

#include "proc_env.hpp"

namespace {

using itest::LmpProc;    // (proc_env pulls the whole harness; llmp unused here)
using itest::MockProc;
using itest::RawConn;
using llmp::json::Value;
using llmp::test::latency;
using llmp::test::wait_until;

// Tolerance CHECK with the kit's report line (the kit ships only exact
// CHECK_EQ — these timings are computed floats, not sentinel ints).
inline void check_near(double got, double want, double eps, const char* what,
                       const char* file, int line) {
  if (!(std::fabs(got - want) < eps))
    ::llmp::test::report(file, line,
                         std::string("CHECK_NEAR(") + what + ") -> " +
                             std::to_string(got) + " vs " + std::to_string(want));
}
#define CHECK_NEAR(got, want, eps, what) \
  check_near((got), (want), (eps), (what), __FILE__, __LINE__)

// GET path → parsed JSON (fresh connection, full response read). Accepts
// arrays too — modern /slots IS one.
Value fetch_json(uint16_t port, const std::string& path) {
  RawConn c;
  REQUIRE(c.connect(port));
  REQUIRE(c.get(path));
  REQUIRE(c.await_complete(latency(10000)));
  const auto parsed = llmp::json::parse(c.body());
  const auto* v = std::get_if<Value>(&parsed);
  REQUIRE_MSG(v != nullptr && (v->is_object() || v->is_array()),
              "GET " + path + " is not JSON");
  return *v;
}

// POST /completion → parsed response (also asserts 200 for the happy path).
Value post_completion(uint16_t port, const std::string& body) {
  RawConn c;
  REQUIRE(c.connect(port));
  REQUIRE(c.post("/completion", body));
  REQUIRE(c.await_complete(latency(10000)));
  REQUIRE(c.status() == 200);
  const auto parsed = llmp::json::parse(c.body());
  const auto* v = std::get_if<Value>(&parsed);
  REQUIRE_MSG(v != nullptr && v->is_object(), "/completion answer is not JSON");
  return *v;
}

// Witness that a request occupies a mock slot RIGHT NOW: modern /slots shape
// marks the slot "processing" (the busy flag spans the whole paced stream).
int mock_active(uint16_t port) {
  const Value v = fetch_json(port, "/slots");
  if (v.has("active_requests"))
    return static_cast<int>(v.at("active_requests").as_int(0));
  int n = 0;
  for (size_t i = 0; i < v.size(); ++i)
    if (v.at(i).at("state").as_string() == "processing") ++n;
  return n;
}

std::pair<double, double> metrics_totals(uint16_t port) {
  const Value m = fetch_json(port, "/metrics");
  return {static_cast<double>(m.at("totals").at("output_tokens").as_int(0)),
          m.at("totals").at("decode_ms").as_double(-1.0)};
}

MockProc make_mock(const std::vector<std::string>& extra) {
  std::vector<std::string> a{"--port", "0", "--metrics-shape", "strata"};
  for (const auto& e : extra) a.push_back(e);
  return MockProc{std::move(a)};
}

// A parse error exits BY ITSELF (usage → exit 2). MockProc::terminate()
// SIGTERMs first — delivered to a child still mid-usage-write that converts
// the failed exit(2) into a signal-death (WEXITSTATUS 0), a race seen in
// practice. So the parse matrix reaps a RAW spawn and reads the true code.
int spawn_exit_code(const std::vector<std::string>& args) {
  std::vector<std::string> all{mtest::g_binary};
  for (const auto& a : args) all.push_back(a);
  const pid_t pid = ::fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
    }
    std::vector<char*> argv;
    for (auto& s : all) argv.push_back(const_cast<char*>(s.c_str()));
    argv.push_back(nullptr);
    ::execv(mtest::g_binary.c_str(), argv.data());
    _exit(127);
  }
  int st = 0;
  // BOUNDED reap: a parse error exits by itself in milliseconds; a child
  // that never exits is a parse_matrix FAILURE, not something to wait on
  // (an unbounded waitpid here hung the suite for minutes once).
  const auto deadline = std::chrono::steady_clock::now() + latency(10000);
  for (;;) {
    const pid_t r = ::waitpid(pid, &st, WNOHANG);
    if (r == pid) break;
    if (std::chrono::steady_clock::now() > deadline) {
      ::kill(pid, SIGKILL);
      ::waitpid(pid, &st, 0);
      return -1;  // still "listening instead of failing to parse"
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

}  // namespace

TEST(load_curve_parse_matrix) {
  // Malformed values die at parse_args → usage + exit 2 (never a listening
  // mock with a half-parsed curve). port()==0 witnesses "never got ready".
  for (const char* bad : {"pow:0.5", "pow:1:2", "pow:a:2:1", "pow:1:0:1",
                          "pow:1:2:1:3", "pow::1:1", "pow:1:x:1", "wobble"}) {
    CHECK_EQ_MSG(spawn_exit_code({"--port", "0", "--load-curve", bad}), 2,
                 std::string("exit code for ") + bad);
  }
  for (const char* ok : {"flat", "reciprocal", "pow:0:1:0", "pow:0.5:2:2",
                         "pow:1:1:1", "pow:2:4:0.5"}) {
    MockProc m{{"--port", "0", "--load-curve", ok}};
    REQUIRE_MSG(m.port() != 0, std::string("--load-curve ") + ok + " must boot");
    CHECK_EQ(m.terminate(), 0);
  }
}

TEST(pow_curve_bends_reported_timings) {
  // speed 100, knot 2, a1 0.5, a2 2: k=1 is nominal; k=2 (≤kstar) is ÷√2.
  // The stream (150 tok @ 100/s ≈ 1.5 s paced) HOLDS a slot for its window,
  // so a non-stream completion admitted beside it truthfully reports k=2.
  MockProc m{make_mock({"--slots", "2", "--speed", "100", "--tokens", "150",
                        "--load-curve", "pow:0.5:2:2"})};
  REQUIRE_MSG(m.started() && m.port() != 0, "mockllama spawn failed");

  const Value r1 =
      post_completion(m.port(), R"({"prompt":"hi","n_predict":16,"stream":false})");
  CHECK_EQ(r1.at("timings").at("predicted_n").as_int(-1), 16);
  CHECK_NEAR(r1.at("timings").at("predicted_ms").as_double(0), 160.0, 0.01,
             "k=1 timings must stay nominal");
  CHECK(std::string(r1.at("content").as_string()).rfind("tok0", 0) == 0);
  CHECK(r1.at("stopped").as_bool(false));

  RawConn s;
  REQUIRE(s.connect(m.port()));
  REQUIRE(s.post("/v1/chat/completions", mtest::chat_body("pow hold stream", true)));
  REQUIRE_MSG(wait_until([&] { return mock_active(m.port()) >= 1; }, latency(5000)),
              "stream never occupied a slot");
  const Value r2 =
      post_completion(m.port(), R"({"prompt":"hi","n_predict":40,"stream":false})");
  const double want = 40 * 1000.0 / (100.0 / std::pow(2.0, 0.5));  // 565.6854…
  CHECK_NEAR(r2.at("timings").at("predicted_ms").as_double(0), want, 0.01,
             "k=2 must trace k^-a1 up to the knot");
  REQUIRE(s.await_complete(latency(30000)));  // drain the stream
  CHECK_EQ(m.terminate(), 0);
}

TEST(reciprocal_identity_preserved) {
  // v0.4 regression: "reciprocal" stays the EXACT ÷k form (taddy-class),
  // 40 tok ÷ (100/2) = 800.0 ms — the value test_tune_load's bin asserts pin.
  MockProc m{make_mock({"--slots", "2", "--speed", "100", "--tokens", "150",
                        "--load-curve", "reciprocal"})};
  REQUIRE_MSG(m.started() && m.port() != 0, "mockllama spawn failed");
  RawConn s;
  REQUIRE(s.connect(m.port()));
  REQUIRE(s.post("/v1/chat/completions", mtest::chat_body("recip hold stream", true)));
  REQUIRE_MSG(wait_until([&] { return mock_active(m.port()) >= 1; }, latency(5000)),
              "stream never occupied a slot");
  const Value r =
      post_completion(m.port(), R"({"prompt":"hi","n_predict":40,"stream":false})");
  CHECK_NEAR(r.at("timings").at("predicted_ms").as_double(0), 800.0, 0.01,
             "reciprocal curve must stay the exact ÷k form");
  REQUIRE(s.await_complete(latency(30000)));
  CHECK_EQ(m.terminate(), 0);
}

TEST(count_load_metrics_are_per_slot) {
  // Vendor accounting (llmp-spec §7.1 O2): totals.output_tokens += every
  // generation's tokens; totals.decode_ms += each generation's OWN reported
  // decode window (per-slot seconds — at k streams the same wall window is
  // counted k times). So Δout ÷ Δdecode is a per-slot rate, NEVER the
  // aggregate, and the numbers are exactly the reported timings replayed.
  MockProc m{make_mock({"--slots", "2", "--speed", "100", "--tokens", "150",
                        "--metrics-count-load"})};
  REQUIRE_MSG(m.started() && m.port() != 0, "mockllama spawn failed");

  const auto [base_out, base_dec] = metrics_totals(m.port());
  CHECK_NEAR(base_out, 877611.0, 0.5, "count-load base = the replay base");
  CHECK_NEAR(base_dec, 28535712.3, 0.01, "count-load base decode");

  post_completion(m.port(), R"({"prompt":"hi","n_predict":16,"stream":false})");

  RawConn s;
  REQUIRE(s.connect(m.port()));
  REQUIRE(s.post("/v1/chat/completions", mtest::chat_body("accrue stream", true)));
  REQUIRE_MSG(wait_until([&] { return mock_active(m.port()) >= 1; }, latency(5000)),
              "stream never occupied a slot");
  // k=1 here (flat default): 40 tok = 400 ms of per-slot decode time.
  post_completion(m.port(), R"({"prompt":"hi","n_predict":40,"stream":false})");
  REQUIRE(s.await_complete(latency(30000)));

  const auto [out, dec] = metrics_totals(m.port());
  // tokens: 16 + 40 + 150 (the streamed generation counts too — the mock
  // counts what it reports).
  CHECK(out - base_out == 206.0);
  // decode_ms: 160 + 400 + 1500 — every window SOLO (flat curve), summed.
  CHECK_NEAR(dec - base_dec, 2060.0, 0.05,
             "decode_ms must sum each generation's reported window");
  // The per-slot law: Δout ÷ Δdecode = 100 tok/s here and may NEVER exceed
  // the solo rate the way an aggregate accounting would.
  CHECK_NEAR(206.0 / ((dec - base_dec) / 1000.0), 100.0, 0.1,
             "Δout ÷ Δdecode is the PER-SLOT rate");
  CHECK_EQ(m.terminate(), 0);
}

TEST(legacy_completion_surface_rules) {
  MockProc m{make_mock({"--slots", "1", "--speed", "200", "--tokens", "8"})};
  REQUIRE_MSG(m.started() && m.port() != 0, "mockllama spawn failed");

  {  // GET is not the legacy verb
    RawConn c;
    REQUIRE(c.connect(m.port()));
    REQUIRE(c.get("/completion"));
    REQUIRE(c.await_complete(latency(5000)));
    CHECK_EQ(c.status(), 405);
  }
  {  // streaming on the legacy surface: refused (the probe never streams)
    RawConn c;
    REQUIRE(c.connect(m.port()));
    REQUIRE(c.post("/completion", R"({"prompt":"x","stream":true})"));
    REQUIRE(c.await_complete(latency(5000)));
    CHECK_EQ(c.status(), 400);
  }
  {  // garbage body
    RawConn c;
    REQUIRE(c.connect(m.port()));
    REQUIRE(c.post("/completion", "not json"));
    REQUIRE(c.await_complete(latency(5000)));
    CHECK_EQ(c.status(), 400);
  }
  // n_predict absent ⇒ --tokens (8) at nominal speed: 40 ms.
  const Value r = post_completion(m.port(), R"({"prompt":"hi"})");
  CHECK_NEAR(r.at("timings").at("predicted_ms").as_double(0), 40.0, 0.01,
             "no n_predict ⇒ --tokens at nominal speed");
  CHECK_EQ(r.at("timings").at("predicted_n").as_int(-1), 8);
  CHECK_EQ(m.terminate(), 0);
}

TEST(static_metrics_replay_untouched_by_default) {
  // The v0.4 behavior the parse tests rely on: without --metrics-count-load
  // the scoreboard is the captured static replay — a generation changes
  // NOTHING.
  MockProc m{make_mock({"--slots", "1", "--speed", "200", "--tokens", "8"})};
  REQUIRE_MSG(m.started() && m.port() != 0, "mockllama spawn failed");
  const auto before = metrics_totals(m.port());
  RawConn c;
  REQUIRE(c.connect(m.port()));
  REQUIRE(c.post("/v1/completions", R"({"prompt":"replay must not move"})"));
  REQUIRE(c.await_complete(latency(5000)));
  const auto after = metrics_totals(m.port());
  CHECK(before.first == after.first);
    CHECK(before.second == after.second);
  CHECK_EQ(m.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

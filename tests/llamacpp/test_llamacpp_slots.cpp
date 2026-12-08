// llamacpp module suite II — /slots parsing, erase policy, probe isolation
// (llamacpp.md §4: test_slots_parse, test_erase, test_probe_isolation).
// Golden payloads need responses live mockllama cannot produce (paused slots,
// prompt_id, schema drift, garbage, 500 erases) → scripted CannedServer on
// loopback that the REAL http::Client::probe talks to (llamacpp §4: no fake
// Client seam exists in http). test_probe_isolation runs on the wall clock
// because §3/§4 pin the wedged-probe bound to real time. Timing only via
// llmp::test::latency() slack.
#include <llmp/test/test.hpp>
#include <llmp/http/sse.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "llamacpp_test.hpp"

namespace {

using namespace lltest;
namespace json = llmp::json;
using llmp::llamacpp::Adapter;
using llmp::llamacpp::HealthPoller;
using llmp::llamacpp::SlotInfo;
using Clock = std::chrono::steady_clock;

void require_binary() {
  REQUIRE_MSG(!mtest::g_binary.empty(), "mockllama binary not found (set LLMP_MOCKLLAMA)");
}

int64_t state_int(uint16_t port, const char* field) {
  auto c = make_client(port);
  return get_json(c, "/control/state").at(field).as_int();
}

std::string to_str(uint16_t p) { return std::to_string(p); }

// A slots payload exercising the documented schema drift (§1/§3).
const char* kGoldenSlots =
    "[{\"id\":0,\"state\":\"idle\",\"n_ctx\":4096,\"n_prompt\":10,\"n_cache\":8,"
    "\"n_predict\":4,\"cache_prompt\":true,\"prompt_id\":\"abc123\","
    "\"future_field\":{\"x\":1}},"
    "{\"id\":1,\"state\":\"processing\",\"n_ctx\":4096,\"n_prompt\":5,\"n_cache\":5,"
    "\"n_predict\":0,\"cache_prompt\":false,\"speculative\":{\"draft\":\"d\"}},"
    "{\"id\":2,\"state\":\"paused\",\"n_ctx\":2048,\"n_prompt\":0,\"n_cache\":0,"
    "\"n_predict\":-1}]";

}  // namespace

// -------------------------------------------------------------- test_slots_parse

TEST(test_slots_parse) {
  // Golden payloads through the REAL probe path (CannedServer, §4).
  CannedServer srv([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, kGoldenSlots};
  });
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  Adapter* a = env.ptrs[0];

  std::string err;
  auto slots = a->get_slots(err);
  REQUIRE_MSG(slots.has_value(), "golden parse must succeed");
  REQUIRE(slots->size() == std::size_t{3});
  const SlotInfo& s0 = (*slots)[0];
  CHECK_EQ(s0.id, int64_t{0});
  CHECK_EQ(s0.state, std::string("idle"));
  CHECK_EQ(s0.n_ctx, int64_t{4096});
  CHECK_EQ(s0.n_prompt, int64_t{10});
  CHECK_EQ(s0.n_cache, int64_t{8});
  CHECK_EQ(s0.n_predict, int64_t{4});
  CHECK(s0.cache_prompt);
  CHECK_EQ(s0.prompt_id, std::string("abc123"));  // with prompt_id
  CHECK_EQ((*slots)[1].state, std::string("processing"));
  CHECK_EQ((*slots)[1].prompt_id, std::string(""));  // without prompt_id
  CHECK_FALSE((*slots)[1].cache_prompt);             // defaults per struct
  CHECK_EQ((*slots)[2].state, std::string("paused"));
  CHECK_EQ((*slots)[2].n_predict, int64_t{-1});

  // Schema drift (§3): n_cache ABSENT → -1 (unknown).
  CannedServer drift([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, "[{\"id\":7,\"state\":\"idle\",\"n_ctx\":4096}]"};
  });
  REQUIRE(drift.started());
  PollerEnv env2({drift.port()});
  auto s2 = env2.ptrs[0]->get_slots(err);
  REQUIRE(s2.has_value());
  REQUIRE(s2->size() == std::size_t{1});
  CHECK_EQ((*s2)[0].n_cache, int64_t{-1});   // unknown, not 0 (§3)
  CHECK_EQ((*s2)[0].n_prompt, int64_t{-1});  // same rule: unreported ≠ empty
  CHECK_EQ((*s2)[0].n_ctx, int64_t{4096});

  // Empty array → valid empty list; garbage / non-array JSON → nullopt (§4);
  // arrays of non-object elements are ignored (drift tolerance).
  CannedServer empty_srv([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, "[]"};
  });
  CannedServer garbage_srv([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, "not json at all"};
  });
  CannedServer object_srv([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, "{\"id\":0}"};  // non-array JSON
  });
  CannedServer elems_srv([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, "[1,2,3]"};  // garbage elements
  });
  REQUIRE(empty_srv.started() && garbage_srv.started() && object_srv.started() &&
          elems_srv.started());
  PollerEnv env3({empty_srv.port(), garbage_srv.port(), object_srv.port(), elems_srv.port()});
  auto empty = env3.ptrs[0]->get_slots(err);
  REQUIRE(empty.has_value());
  CHECK_EQ(empty->size(), std::size_t{0});
  CHECK_FALSE(env3.ptrs[1]->get_slots(err).has_value());  // unparsable → nullopt
  CHECK_FALSE(err.empty());
  CHECK_FALSE(env3.ptrs[2]->get_slots(err).has_value());  // JSON but not an array
  auto elems = env3.ptrs[3]->get_slots(err);
  REQUIRE(elems.has_value());                             // junk elements dropped
  CHECK_EQ(elems->size(), std::size_t{0});

  // 501 → nullopt, NOT an error state (§2): no alert from plain observability.
  CannedServer disabled([](const std::string&, const std::string&) {
    return CannedServer::Resp{501, "{\"error\":{\"message\":\"slot management is disabled\"}}"};
  });
  REQUIRE(disabled.started());
  PollerEnv env4({disabled.port()});
  auto s4 = env4.ptrs[0]->get_slots(err);
  CHECK_FALSE(s4.has_value());
  CHECK_CONTAINS(err, "501");
  CHECK_EQ(env4.sink.count<status::EvAlert>(), std::size_t{0});

  // Live mockllama goldens (§1): fresh slots idle; cache fields fill after
  // a chat turn.
  require_binary();
  MockProc m({"--port", "0", "--slots", "2", "--speed", "2000", "--tokens", "2"});
  REQUIRE(m.started() && m.port() > 0);
  PollerEnv env5({m.port()});
  auto fresh = env5.ptrs[0]->get_slots(err);
  REQUIRE(fresh.has_value());
  REQUIRE(fresh->size() == std::size_t{2});
  CHECK_EQ((*fresh)[0].state, std::string("idle"));
  CHECK_EQ((*fresh)[0].n_cache, int64_t{0});
  const auto resp = env5.clients[0]->post("/v1/chat/completions", http::Headers{},
                                          span_of(mtest::chat_body("cache-me", false)));
  REQUIRE(std::holds_alternative<http::Response>(resp));
  auto used = env5.ptrs[0]->get_slots(err);
  REQUIRE(used.has_value());
  CHECK_EQ((*used)[0].n_prompt, int64_t{14});  // "user\ncache-me\n"
  CHECK((*used)[0].n_cache > 0);
  CHECK_EQ(m.terminate(), 0);
}

// ------------------------------------------------ test_slots_parse_alt_vocab --
//
// llama.cpp does not have ONE /slots vocabulary. Live builds whose /slots is
// answered by a wrapper reply with `is_processing` and `n_prompt_tokens`, and
// carry neither a state string nor a cache counter — captured verbatim from a
// 16-slot box. Reading only the modern names there yielded state "" and
// n_prompt 0 with n_cache unknown, so the panel showed sixteen empty slots on a
// fleet holding two thirds of a 262k context in each. Grouped slots (--parallel)
// are the other shape: `id` becomes an ARRAY, and a number read off an array is
// 0 for every slot, which is how sixteen columns all come to claim they are #0.
TEST(test_slots_parse_alt_vocab) {
  CannedServer alt([](const std::string&, const std::string&) {
    return CannedServer::Resp{200,
        "[{\"id\": 0, \"n_ctx\": 262144, \"is_processing\": false, \"n_prompt_tokens\": 166628},"
        " {\"id\": 1, \"n_ctx\": 262144, \"is_processing\": true, \"n_prompt_tokens\": 208369},"
        " {\"id\": 2, \"n_ctx\": 262144, \"is_processing\": false, \"n_prompt_tokens\": 0}]"};
  });
  REQUIRE(alt.started());
  PollerEnv env({alt.port()});
  std::string err;
  auto slots = env.ptrs[0]->get_slots(err);
  REQUIRE_MSG(slots.has_value(), "the alternate vocabulary must parse, not fail");
  REQUIRE(slots->size() == std::size_t{3});
  CHECK_EQ((*slots)[0].state, std::string("idle"));  // derived from is_processing
  CHECK_EQ((*slots)[1].state, std::string("processing"));
  // ...and the derivation is recorded, because is_processing covers ONLY the
  // prompt-processing phase: measured live, a 90k-token prompt held it true
  // through a 16 s prefill and a 500-token decode left it false throughout.
  // So "idle" here means "not prefilling", not "nothing happening", and a
  // consumer that cannot see this flag would print an idle row for a slot that
  // is mid-decode. Absent `state`, present `is_processing` → prefill_only.
  CHECK((*slots)[0].prefill_only);
  CHECK((*slots)[1].prefill_only);
  CHECK((*slots)[2].prefill_only);
  CHECK_EQ((*slots)[0].n_prompt, int64_t{166628});   // read off n_prompt_tokens
  CHECK_EQ((*slots)[1].n_prompt, int64_t{208369});
  CHECK_EQ((*slots)[2].n_prompt, int64_t{0});        // a REPORTED zero stays 0:
  CHECK_EQ((*slots)[2].n_cache, int64_t{-1});        // empty ≠ unreported
  CHECK_EQ((*slots)[0].n_ctx, int64_t{262144});
  CHECK_EQ((*slots)[0].n_cache, int64_t{-1});  // nothing said → unknown, never 0 (§3)
  CHECK_EQ((*slots)[0].n_predict, int64_t{0});
  CHECK_FALSE((*slots)[0].cache_prompt);       // absent → not asserted either way

  // A backend that answers BOTH vocabularies must be read with the precise names
  // first: falling back to the coarse one would silently downgrade the panel.
  CannedServer both_srv([](const std::string&, const std::string&) {
    return CannedServer::Resp{200,
        "[{\"id\":3,\"state\":\"idle\",\"is_processing\":true,\"n_ctx\":1024,"
        "\"n_prompt\":5,\"n_prompt_tokens\":900,\"n_cache\":7}]"};
  });
  REQUIRE(both_srv.started());
  PollerEnv env2({both_srv.port()});
  auto both = env2.ptrs[0]->get_slots(err);
  REQUIRE(both.has_value());
  CHECK_EQ((*both)[0].state, std::string("idle"));  // state beats is_processing
  CHECK_FALSE((*both)[0].prefill_only);  // the precise vocabulary saw the whole
                                         // request, so no narrower-wording flag
  CHECK_EQ((*both)[0].n_prompt, int64_t{5});        // n_prompt beats n_prompt_tokens
  CHECK_EQ((*both)[0].n_cache, int64_t{7});

  CannedServer grouped([](const std::string&, const std::string&) {
    return CannedServer::Resp{200,
        "[{\"id\":[0,1],\"state\":\"idle\",\"n_ctx\":1024},"
        "{\"id\":[2,3],\"state\":\"processing\",\"n_ctx\":1024}]"};
  });
  REQUIRE(grouped.started());
  PollerEnv env3({grouped.port()});
  auto gs = env3.ptrs[0]->get_slots(err);
  REQUIRE(gs.has_value());
  REQUIRE(gs->size() == std::size_t{2});
  CHECK_EQ((*gs)[0].id, int64_t{0});
  CHECK_EQ((*gs)[1].id, int64_t{2});  // not 0, which is what an array read as a
                                      // number would have given both columns
}

// ------------------------------------------------------------------ test_erase

TEST(test_erase_policy_matrix) {
  // Policy matrix (§2): NEVER processing/paused; idle WITH cached content
  // (n_cache > 0 || n_prompt > 0) erases; both fields absent → every idle
  // slot erases (safe re-prefill loss); idle with zero cache stays.
  CannedServer srv([](const std::string& method, const std::string& path) {
    if (path == "/slots" && method == "GET") {
      return CannedServer::Resp{200,
          "[{\"id\":0,\"state\":\"idle\",\"n_cache\":5,\"n_prompt\":5},"
          "{\"id\":1,\"state\":\"idle\",\"n_cache\":0,\"n_prompt\":3},"
          "{\"id\":2,\"state\":\"idle\",\"n_cache\":0,\"n_prompt\":0},"
          "{\"id\":3,\"state\":\"idle\"},"
          "{\"id\":4,\"state\":\"processing\",\"n_cache\":9,\"n_prompt\":9},"
          "{\"id\":5,\"state\":\"paused\",\"n_cache\":9,\"n_prompt\":9}]"};
    }
    return CannedServer::Resp{200, "{\"status\":\"ok\"}"};
  });
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  Adapter* a = env.ptrs[0];
  std::string err;
  const int n = a->erase_idle_slots(err, t_at(1000));
  CHECK_EQ(n, 3);  // slots 0, 1, 3 — and ONLY those
  const auto lines = srv.request_lines();
  size_t posts = 0;
  for (const auto& l : lines) {
    if (l.rfind("POST", 0) != 0) continue;
    ++posts;
    CHECK(l.find("?action=erase") != std::string::npos);
    CHECK(l == "POST /slots/0?action=erase HTTP/1.1" ||
          l == "POST /slots/1?action=erase HTTP/1.1" ||
          l == "POST /slots/3?action=erase HTTP/1.1");
  }
  CHECK_EQ(posts, std::size_t{3});
  CHECK_EQ(a->erase_count(), uint64_t{3});
  CHECK_EQ(a->last_erase(), t_at(1000));
}

TEST(test_erase_debounce_and_gauges) {
  // Debounce on the FAKE clock (§3): ≤ one erase round per tick_interval.
  CannedServer srv([](const std::string&, const std::string& path) {
    if (path == "/slots") {
      return CannedServer::Resp{200,
          "[{\"id\":0,\"state\":\"idle\",\"n_cache\":4,\"n_prompt\":4}]"};
    }
    return CannedServer::Resp{200, "{\"status\":\"ok\"}"};
  });
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  Adapter* a = env.ptrs[0];
  std::string err;

  CHECK_EQ(a->erase_idle_slots(err, t_at(0)), 1);  // first round runs
  CHECK(srv.count("GET /slots") == std::size_t{1});
  CHECK_EQ(a->erase_idle_slots(err, t_at(999)), 0);         // debounced: NO I/O
  CHECK(srv.count("GET /slots") == std::size_t{1});
  CHECK_EQ(a->erase_idle_slots(err, t_at(1000)), 1);        // window passed
  CHECK(srv.count("GET /slots") == std::size_t{2});
  CHECK_EQ(a->erase_count(), uint64_t{2});
  CHECK_EQ(a->last_erase(), t_at(1000));
}

TEST(test_erase_501_warn_once_no_retry) {
  CannedServer srv([](const std::string&, const std::string&) {
    return CannedServer::Resp{501, "{\"error\":{\"message\":\"slot management is disabled\"}}"};
  });
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  Adapter* a = env.ptrs[0];
  std::string err;
  CHECK_EQ(a->erase_idle_slots(err, t_at(0)), 0);
  CHECK_EQ(env.sink.count_alert("slots_unsupported"), std::size_t{1});  // warn ONCE
  // Feature unavailable: later calls (past the debounce window) stop attempting.
  CHECK_EQ(a->erase_idle_slots(err, t_at(10000)), 0);
  CHECK_EQ(a->erase_idle_slots(err, t_at(20000)), 0);
  CHECK_EQ(srv.count("GET /slots"), std::size_t{1});  // no retry traffic
  CHECK_EQ(env.sink.count_alert("slots_unsupported"), std::size_t{1});
}

TEST(test_erase_failure_logged_routing_unaffected) {
  // Erase 500 → EvAlert{erase_failed} + err text; ROUTING unaffected (no
  // EvBackendState ever emitted by the erase path).
  CannedServer srv([](const std::string& method, const std::string& path) {
    if (path == "/slots" && method == "GET") {
      return CannedServer::Resp{200,
          "[{\"id\":0,\"state\":\"idle\",\"n_cache\":7,\"n_prompt\":7}]"};
    }
    return CannedServer::Resp{500, "{\"error\":{\"message\":\"boom\"}}"};
  });
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  env.router->on_health(1, true, "up", t_at(0));  // route it healthy first
  Adapter* a = env.ptrs[0];
  std::string err;
  CHECK_EQ(a->erase_idle_slots(err, t_at(0)), 0);
  CHECK_CONTAINS(err, "HTTP 500");
  CHECK_EQ(env.sink.count_alert("erase_failed"), std::size_t{1});
  CHECK_EQ(a->erase_count(), uint64_t{0});
  CHECK(env.healthy(1, t_at(0)));  // routing state untouched…
  env.sink.clear();
  a->erase_idle_slots(err, t_at(1000));
  CHECK_EQ(env.sink.count<status::EvBackendState>(), std::size_t{0});  // …always

  // /slots read failure inside the erase flow → erase_failed too (§3).
  CannedServer bad([](const std::string&, const std::string&) {
    return CannedServer::Resp{500, "{\"error\":{\"message\":\"slots read boom\"}}"};
  });
  REQUIRE(bad.started());
  PollerEnv env2({bad.port()});
  CHECK_EQ(env2.ptrs[0]->erase_idle_slots(err, t_at(0)), 0);
  CHECK_EQ(env2.sink.count_alert("erase_failed"), std::size_t{1});
}

TEST(test_erase_live_mockllama_and_processing) {
  // End-to-end with mockllama: chat fills the slot cache → erase clears it
  // (mock counts it in --state-file/erase_count). A HELD (processing) request
  // is never erased; after release the idle slot is.
  require_binary();
  MockProc m({"--port", "0", "--slots", "1", "--hold", "--control-port", "0",
              "--speed", "2000", "--tokens", "2"});
  REQUIRE(m.started() && m.port() > 0);
  REQUIRE_MSG(m.control_port() > 0, "control-port handshake missing");
  PollerEnv env({m.port()});
  Adapter* a = env.ptrs[0];
  auto ctrl = make_client(m.control_port());

  // Park one streaming request (slot = processing, held forever until release).
  std::atomic<bool> no_cancel{false};
  std::atomic<bool> done{false};
  std::thread th([&] {
    const auto r = env.clients[0]->post_stream(
        "/v1/chat/completions", http::Headers{}, span_of(mtest::chat_body("hold", true)),
        [](const http::Client::Head&) {},  // on_head (#22): unused here
        [](std::span<const std::byte>) { return true; }, no_cancel);
    (void)r;
    done.store(true);
  });
  // Joins the worker on EVERY exit path: a REQUIRE throw must not unwind past
  // a joinable thread — kill the mock first so the stream EOFs (pattern from
  // test_mockllama.cpp ThreadCleanup; declared after both).
  struct Cleanup {
    MockProc& m;
    std::thread& th;
    std::atomic<bool>& cancel;
    bool ok = false;
    ~Cleanup() {
      if (!ok) {
        cancel.store(true);
        m.kill_now();
      }
      if (th.joinable()) th.join();
    }
  } cleanup{m, th, no_cancel};
  REQUIRE(llmp::test::wait_until(
      [&] { return state_int(m.control_port(), "held_requests") == 1; },
      llmp::test::latency(4000)));

  std::string err;
  auto slots = a->get_slots(err);
  REQUIRE(slots.has_value());
  REQUIRE(slots->size() == std::size_t{1});
  CHECK_EQ((*slots)[0].state, std::string("processing"));
  CHECK_EQ(a->erase_idle_slots(err, t_at(1000)), 0);   // NEVER a processing slot
  CHECK_EQ(state_int(m.control_port(), "erase_count"), int64_t{0});

  // Release → stream completes → slot idle WITH cached content → erasable.
  get_json(ctrl, "/control/release?n=all");
  REQUIRE(llmp::test::wait_until([&] { return done.load(); }, llmp::test::latency(5000)));
  th.join();
  const TimePoint later = t_at(5000);  // past the debounce window
  CHECK_EQ(a->erase_idle_slots(err, later), 1);
  CHECK_EQ(a->erase_count(), uint64_t{1});
  CHECK_EQ(state_int(m.control_port(), "erase_count"), int64_t{1});
  slots = a->get_slots(err);
  REQUIRE(slots.has_value());
  CHECK_EQ((*slots)[0].n_cache, int64_t{0});  // cache actually cleared
  cleanup.ok = true;
  CHECK_EQ(m.terminate(), 0);
}

// ---------------------------------------------------------- test_probe_isolation

TEST(test_probe_isolation) {
  // THREE mockllamas, #2 wedged (--fail-hang: TCP accepted, never answered).
  // Accelerated config (llamacpp §4): probe_timeout 0.4 s, health-interval
  // 0.2 s so a wedged iteration demonstrably exceeds the interval; offline
  // cadence pinned to the same 0.2 s (Options here are built directly — the
  // CLI spelling lives in app). Wall clock: §3 pins the probe bound to REAL
  // time; scheduling math is trivial (single due set).
  require_binary();
  const int p1 = llmp::test::LoopbackPort();
  const int p2 = llmp::test::LoopbackPort();
  const int p3 = llmp::test::LoopbackPort();
  REQUIRE(p1 > 0 && p2 > 0 && p3 > 0);
  MockProc m1({"--port", to_str(uint16_t(p1)), "--control-port", "0"});
  MockProc m2({"--port", to_str(uint16_t(p2)), "--fail-hang", "--control-port", "0"});
  MockProc m3({"--port", to_str(uint16_t(p3)), "--control-port", "0"});
  REQUIRE(m1.started() && m1.port() > 0);
  REQUIRE(m2.started() && m2.port() > 0);
  REQUIRE_MSG(m3.started() && m3.port() > 0, "third mock spawn failed");

  const Duration probe_timeout{400};
  const Duration interval{200};
  PollerEnv env({uint16_t(p1), uint16_t(p2), uint16_t(p3)}, probe_timeout);
  env.opts.health_interval = interval;
  env.opts.offline_probe_interval = interval;
  env.poller = std::make_unique<HealthPoller>(env.ptrs, *env.router, env.models, env.opts);

  // The wedged probe TRANSACTION itself is bounded by probe_timeout (§3).
  std::string err;
  const auto t_direct0 = Clock::now();
  CHECK_FALSE(env.ptrs[1]->probe_health(llmp::util::now(), err));
  const auto direct_ms = std::chrono::duration_cast<Duration>(Clock::now() - t_direct0);
  CHECK(direct_ms <= probe_timeout + llmp::test::latency(300));
  CHECK_CONTAINS(err, "RecvTimeout");

  // Phase A: poll while wedged. The wedged backend goes Unhealthy; the
  // healthy pair keeps its cadence (worst-case HOL = one probe_timeout).
  const int64_t c1_start = state_int(m1.port(), "health_probe_count");
  const int64_t c2_start = state_int(m2.control_port(), "health_probe_count");
  const auto win0 = Clock::now();
  const auto phase_a = win0 + interval * 8 + llmp::test::latency(600);
  while (Clock::now() < phase_a) {
    env.poller->tick(llmp::util::now());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  const auto win_ms = std::chrono::duration_cast<Duration>(Clock::now() - win0).count();
  const int64_t c1 = state_int(m1.port(), "health_probe_count") - c1_start;
  const int64_t c2 = state_int(m2.control_port(), "health_probe_count") - c2_start;
  CHECK_FALSE(env.healthy(2, llmp::util::now()));     // wedged → Unhealthy on timeout
  const auto now_tp = llmp::util::now();
  CHECK(env.healthy(1, now_tp));
  CHECK(env.healthy(3, now_tp));
  CHECK(c2 >= 1);  // wedged backend really was probed (and timed out)
  // Cadence HOL bound: healthy probes never slower than one-per-iteration
  // plus at most probe_timeout of head-of-line blocking per gap (≤ Δ/(i+pt)),
  // and never faster than the interval (≤ Δ/i + 1). test::latency slack is
  // already baked into the window.
  CHECK(c1 >= win_ms / (interval + probe_timeout).count() - 1);
  CHECK(c1 <= win_ms / interval.count() + 2);

  // ONE probe_iteration_overrun per down→overrun transition — no repeats
  // while wedged (§4: recording sink sees exactly one alert).
  CHECK_EQ(env.sink.count_alert("probe_iteration_overrun"), std::size_t{1});

  // Recovery: wedged mock dies → refused (fast) → iterations FIT → latch
  // clears; no new alert fires.
  m2.kill_now();
  const auto phase_b = Clock::now() + interval * 3 + llmp::test::latency(400);
  while (Clock::now() < phase_b) {
    env.poller->tick(llmp::util::now());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  CHECK_EQ(env.sink.count_alert("probe_iteration_overrun"), std::size_t{1});

  // Re-overrun: wedged server returns on the SAME port → a NEW alert.
  MockProc m2b({"--port", to_str(uint16_t(p2)), "--fail-hang", "--control-port", "0"});
  REQUIRE_MSG(m2b.started() && m2b.port() > 0, "wedged restart failed");
  const auto phase_c = Clock::now() + interval * 8 + llmp::test::latency(600);
  while (Clock::now() < phase_c) {
    env.poller->tick(llmp::util::now());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  CHECK_EQ(env.sink.count_alert("probe_iteration_overrun"), std::size_t{2});
  CHECK(env.healthy(1, llmp::util::now()));  // healthy pair unaffected throughout
  CHECK(env.healthy(3, llmp::util::now()));
}

// Custom main (not TEST_MAIN): cases need argv[0] to locate mockllama.
int main(int argc, char** argv) {
  mtest::resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

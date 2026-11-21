// tests/integration — app-integration §3 test_wedged_backend
// (probe-isolation end-to-end; llamacpp §2/§3/§4, llmp-spec §7.4/§5.3):
// mockllama #2 runs --fail-hang (accepts the TCP conn, NEVER responds —
// probes neither refuse nor answer).
//
// CONFIG NOTE (honest spec reading): the §4 spelling "--probe-timeout 0.3
// --health-interval 1" cannot itself produce the REQUIRED exactly-one
// `probe_iteration_overrun` WARN — with one wedged backend an iteration
// costs ≈ one probe_timeout (0.3 s) and the overrun predicate is
// "iteration > --health-interval" (llamacpp §3). The llamacpp unit test
// test_probe_isolation resolves this with probe_timeout > health_interval
// (0.4 / 0.2); this integration scenario keeps that ratio:
// `--probe-timeout 0.4 --health-interval 0.2`, so the overrun semantics AND
// the ≤ probe_timeout per-iteration HOL bound are both exercised for real.
//
// Pinned (test 1): #2 goes DOWN via probe TIMEOUT (last_error RecvTimeout,
// not ConnectRefused); the two survivors' probe cadence (their own
// /control/state health_probe_count deltas over ≥3 intervals) stays within
// the HOL bound — #2's hang never stalls them beyond one probe_timeout per
// iteration; EXACTLY ONE probe_iteration_overrun WARN line for the
// down→overrun transition across ≥5 intervals (counted in the captured log
// — no per-tick spam); fresh AND warm conversations keep flowing to the
// healthy pair.
//
// Pinned (test 2): /stats gauges under held + queued load — with both
// healthy backends slot-full (mockllama --hold) and one queued waiter,
// oldest_lease_age_s > 0 and queued_oldest_age_s > 0; after release +
// complete drain both return to EXACTLY 0.0 through the REAL pipeline
// (no renderer clamp — the Router gauge returns 0.0 at the source, §5.3).
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace itest;

std::string filler(int i) {
  std::string s = "wedged conversation " + std::to_string(i) + ": ";
  while (s.size() < 1150) s += "one-two-three-four-five-six ";
  return s;
}

std::string chat(int i, bool turn2) {
  std::string body =
      "{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\",\"content\":\"" +
      filler(i) + "\"}";
  if (turn2)
    body += ",{\"role\":\"assistant\",\"content\":\"ack " + std::to_string(i) +
            "\"},{\"role\":\"user\",\"content\":\"follow-up " + std::to_string(i) + "\"}";
  body += "],\"stream\":true}";
  return body;
}

size_t count_occurrences(const std::string& hay, std::string_view needle) {
  size_t n = 0, at = 0;
  while ((at = hay.find(needle, at)) != std::string::npos) {
    ++n;
    at += needle.size();
  }
  return n;
}

}  // namespace

TEST(wedged_probe_isolation) {
  MockProc alpha{{"--port", "0", "--slots", "1", "--speed", "10", "--tokens", "6",
                  "--control-port", "0"}};
  MockProc wedged{{"--port", "0", "--slots", "1", "--fail-hang"}};
  MockProc charlie{{"--port", "0", "--slots", "1", "--speed", "10", "--tokens", "6",
                    "--control-port", "0"}};
  REQUIRE(alpha.started() && wedged.started() && charlie.started());
  const std::unique_ptr<llmp::http::Client> alpha_ctrl =
      make_client_ptr(alpha.control_port());
  const std::unique_ptr<llmp::http::Client> charlie_ctrl =
      make_client_ptr(charlie.control_port());

  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "alpha=http://127.0.0.1:" + std::to_string(alpha.port()) + ",slots=1,speed=2",
      "--backend",
      "wedged=http://127.0.0.1:" + std::to_string(wedged.port()) + ",slots=1,speed=2",
      "--backend",
      "charlie=http://127.0.0.1:" + std::to_string(charlie.port()) + ",slots=1,speed=2",
      "--probe-timeout", "0.4",
      "--health-interval", "0.2",
      "--offline-probe-interval", "0.2",
      "--queue-timeout", "30",
      "--status-interval", "0"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);

  std::unique_ptr<llmp::http::Client> sc;
  const auto stats = [&] { return http_get_json(stats_client(sc, llmp->port()), "/stats"); };

  // The wedged backend goes DOWN on probe TIMEOUT; the survivors come UP.
  REQUIRE_MSG(wait_until(
                  [&] {
                    const Value st = stats();
                    const Value* w = stats_backend(st, "wedged");
                    const Value* a = stats_backend(st, "alpha");
                    const Value* c = stats_backend(st, "charlie");
                    return w && !w->at("healthy").as_bool(true) && a &&
                           a->at("healthy").as_bool(false) && c &&
                           c->at("healthy").as_bool(false);
                  },
                  latency(10000)),
              "topology never settled:\n" + llmp->log_contents());
  {
    const Value st = stats();
    const Value* w = stats_backend(st, "wedged");
    REQUIRE(w != nullptr);
    const std::string err = std::string(w->at("last_error").as_string());
    CHECK_CONTAINS(err, "RecvTimeout");  // probe TIMEOUT — not refuse, not answer
  }

  // Survivors' cadence over a ≥3-interval window (0.2 s cadence) while #2's
  // probe hangs EVERY iteration: gaps stay within the HOL bound — at most
  // one probe_timeout (+ poll slice) of head-of-line blocking per gap.
  const int64_t a0 = state_int(*alpha_ctrl, "health_probe_count");
  const int64_t c0 = state_int(*charlie_ctrl, "health_probe_count");
  const auto t0 = std::chrono::steady_clock::now();
  std::this_thread::sleep_for(std::chrono::milliseconds(2500));
  const long long win_ms = static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());
  const int64_t da = state_int(*alpha_ctrl, "health_probe_count") - a0;
  const int64_t dc = state_int(*charlie_ctrl, "health_probe_count") - c0;
  // never slower than (interval + one probe_timeout of HOL) per probe…
  CHECK_TRUE(da >= win_ms / (200 + 400) - 1);
  CHECK_TRUE(dc >= win_ms / (200 + 400) - 1);
  // …and never faster than the healthy interval (no probe storm).
  CHECK_TRUE(da <= win_ms / 200 + 2);
  CHECK_TRUE(dc <= win_ms / 200 + 2);
  // The wedged backend itself was probed too (its handler counted the GETs).
  CHECK_TRUE(llmp->log_contents().find("backend wedged DOWN") != std::string::npos);

  // Requests keep flowing to the healthy pair: fresh placement + warm hit.
  RawConn c1;
  REQUIRE_MSG(c1.connect(llmp->port()), "client connect failed");
  REQUIRE(c1.post("/v1/chat/completions", chat(1, false)));
  CHECK_TRUE(c1.await_complete(latency(15000)));
  CHECK_EQ(c1.status(), 200);
  const std::string b1 = c1.header("X-LLMP-Backend");
  CHECK_TRUE(b1 == "alpha" || b1 == "charlie");
  CHECK_TRUE(c1.body().find("[DONE]") != std::string::npos);
  RawConn c2;
  REQUIRE_MSG(c2.connect(llmp->port()), "client connect failed");
  REQUIRE(c2.post("/v1/chat/completions", chat(1, true)));
  CHECK_TRUE(c2.await_complete(latency(15000)));
  CHECK_EQ(c2.header("X-LLMP-Backend"), b1);  // warm conversation stays put

  // EXACTLY ONE probe_iteration_overrun WARN across ≥5 intervals (here ≈12
  // intervals elapsed) — the latch fires once on the down→overrun
  // transition, never per tick.
  const std::string log = llmp->log_contents();
  CHECK_TRUE(log.find("probe_iteration_overrun") != std::string::npos);
  CHECK_EQ(count_occurrences(log, "probe_iteration_overrun"), std::size_t{1});
  CHECK_CONTAINS(log, "warn    probe_iteration_overrun");

  CHECK_TRUE(wait_until([&] {
    const Value st = stats();
    const Value* a = stats_backend(st, "alpha");
    const Value* c = stats_backend(st, "charlie");
    return a && a->at("healthy").as_bool(false) && c && c->at("healthy").as_bool(false);
  }, latency(5000)));  // survivors still Healthy throughout

  CHECK_EQ(llmp->terminate(), 0);
  CHECK_EQ(alpha.terminate(), 0);
  CHECK_EQ(wedged.terminate(), 0);
  CHECK_EQ(charlie.terminate(), 0);
}

TEST(wedged_stats_gauges_move_and_return_to_zero) {
  MockProc alpha{{"--port", "0", "--slots", "1", "--speed", "10", "--tokens", "8", "--hold",
                  "--control-port", "0"}};
  MockProc wedged{{"--port", "0", "--slots", "1", "--fail-hang"}};
  MockProc charlie{{"--port", "0", "--slots", "1", "--speed", "10", "--tokens", "8", "--hold",
                    "--control-port", "0"}};
  REQUIRE(alpha.started() && wedged.started() && charlie.started());
  const std::unique_ptr<llmp::http::Client> alpha_ctrl =
      make_client_ptr(alpha.control_port());
  const std::unique_ptr<llmp::http::Client> charlie_ctrl =
      make_client_ptr(charlie.control_port());

  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "alpha=http://127.0.0.1:" + std::to_string(alpha.port()) + ",slots=1,speed=2",
      "--backend",
      "wedged=http://127.0.0.1:" + std::to_string(wedged.port()) + ",slots=1,speed=2",
      "--backend",
      "charlie=http://127.0.0.1:" + std::to_string(charlie.port()) + ",slots=1,speed=2",
      "--probe-timeout", "0.4",
      "--health-interval", "0.2",
      "--offline-probe-interval", "0.5",
      "--queue-timeout", "30",
      "--status-interval", "0"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);
  REQUIRE_MSG(wait_until(
                  [&] {
                    const Value st = stats(llmp->port());
                    const Value* w = stats_backend(st, "wedged");
                    return stats_backend(st, "alpha") &&
                           stats_backend(st, "alpha")->at("healthy").as_bool(false) &&
                           stats_backend(st, "charlie") &&
                           stats_backend(st, "charlie")->at("healthy").as_bool(false) && w &&
                           !w->at("healthy").as_bool(true);
                  },
                  latency(10000)),
              "topology never settled:\n" + llmp->log_contents());

  std::unique_ptr<llmp::http::Client> sc;
  const auto stats_now = [&] {
    return http_get_json(stats_client(sc, llmp->port()), "/stats");
  };

  // Saturate BOTH healthy slots with held streams (tie-break name order →
  // alpha first, then charlie), then queue a third conversation globally.
  RawConn r1, r2, r3;
  REQUIRE(r1.connect(llmp->port()) && r2.connect(llmp->port()) && r3.connect(llmp->port()));
  REQUIRE(r1.post("/v1/chat/completions", chat(1, false)));
  REQUIRE_MSG(wait_until([&] { return state_int(*alpha_ctrl, "held_requests") == 1; },
                          latency(8000)),
              "r1 never held at alpha");
  REQUIRE(r1.await_head(latency(8000)));
  CHECK_EQ(r1.header("X-LLMP-Backend"), std::string("alpha"));
  REQUIRE(r2.post("/v1/chat/completions", chat(2, false)));
  REQUIRE_MSG(wait_until([&] { return state_int(*charlie_ctrl, "held_requests") == 1; },
                          latency(8000)),
              "r2 never held at charlie");
  REQUIRE(r2.await_head(latency(8000)));
  CHECK_EQ(r2.header("X-LLMP-Backend"), std::string("charlie"));
  REQUIRE(r3.post("/v1/chat/completions", chat(3, false)));
  REQUIRE_MSG(wait_until([&] { return json_num(stats_now(), "queue_depth") == 1; },
                          latency(8000)),
              "r3 never queued:\n" + llmp->log_contents());

  // Gauges MOVE: longest-held lease per busy backend > 0, head-of-queue
  // waiter age > 0.
  REQUIRE_MSG(wait_until(
                  [&] {
                    const Value st = stats_now();
                    const Value* a = stats_backend(st, "alpha");
                    const Value* c = stats_backend(st, "charlie");
                    if (!a || !c) return false;
                    return a->at("oldest_lease_age_s").as_double() > 0.0 &&
                           c->at("oldest_lease_age_s").as_double() > 0.0 &&
                           st.at("queued_oldest_age_s").as_double() > 0.0;
                  },
                  latency(5000)),
              "gauges never moved above zero:\n" + llmp->log_contents());

  // Release alpha: r1 completes (burst), the FIFO head (r3) re-admits there
  // (fewer-active beats warm-penalty), gets held, then completes on release.
  release_held(*alpha_ctrl, 1);
  CHECK_TRUE(r1.await_complete(latency(15000)));
  CHECK_TRUE(r1.body().find("[DONE]") != std::string::npos);
  REQUIRE_MSG(wait_until([&] { return state_int(*alpha_ctrl, "held_requests") == 1; },
                          latency(8000)),
              "r3 never took the freed alpha slot");
  REQUIRE(r3.await_head(latency(8000)));
  CHECK_EQ(r3.header("X-LLMP-Backend"), std::string("alpha"));
  release_held(*alpha_ctrl, 1);
  CHECK_TRUE(r3.await_complete(latency(15000)));
  CHECK_TRUE(r3.body().find("[DONE]") != std::string::npos);
  // Park gate BEFORE release (test_wedged_backend pattern, and the class
  // that deadlocks prefix-affinity when released): r2 must be parked on
  // charlie (held==1), or this release would match zero tickets.
  REQUIRE_MSG(wait_until([&] { return state_int(*charlie_ctrl, "held_requests") == 1; },
                          latency(8000)),
              "r2 never parked on charlie");
  release_held(*charlie_ctrl, 1);
  CHECK_TRUE(r2.await_complete(latency(15000)));
  CHECK_TRUE(r2.body().find("[DONE]") != std::string::npos);

  // Full drain, then both gauges are EXACTLY 0.0 through the real /stats
  // pipeline (the §5.3 "return to 0 when idle" law, no renderer clamp).
  REQUIRE_MSG(wait_until(
                  [&] {
                    const Value st = stats_now();
                    return json_num(st, "queue_depth") == 0 &&
                           json_num(st, "requests_in_flight") == 0;
                  },
                  latency(8000)),
              "queue never drained:\n" + llmp->log_contents());
  const Value st = stats_now();
  CHECK_TRUE(st.at("queued_oldest_age_s").is_number());
  CHECK_TRUE(st.at("queued_oldest_age_s").as_double() == 0.0);  // EXACTLY zero
  for (const char* name : {"alpha", "wedged", "charlie"}) {
    const Value* b = stats_backend(st, name);
    REQUIRE(b != nullptr);
    CHECK_TRUE(b->at("oldest_lease_age_s").is_number());
    CHECK_TRUE(b->at("oldest_lease_age_s").as_double() == 0.0);  // EXACTLY zero
  }

  CHECK_EQ(llmp->terminate(), 0);
  CHECK_EQ(alpha.terminate(), 0);
  CHECK_EQ(wedged.terminate(), 0);
  CHECK_EQ(charlie.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

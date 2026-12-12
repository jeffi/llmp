// tests/integration — test_tune_measured (M7, llmp-spec §7.1 measured tier,
// decision #39) on the real binaries. Four claims, each paired with the
// --tune=cache contrast that isolates it:
//
//   A  trust beats hot: the trust gate (n_eff ≥ 5 — a few clean k=1
//      samples) flips placement to a box whose hint UNDERSTATES it while
//      its bins are still below the hot gate (20). Cache tier: same fleet,
//      same traffic, stays loyal to the hot-but-slower box — and grows no
//      `measured` key at all (the freeze).
//   B  O2 reaches BELOW the noise gate: completions with tokens <
//      min_stream_tokens never enter any bin (tps_by_k stays empty), yet
//      the scoreboard path (--ui-backend-metrics against a mock counting
//      its own loads, held requests keeping k̄ ≥ 1) still reopens trust
//      and flips placement. Cache tier: the same holds teach nothing.
//   C  idle probes re-open trust: a box traffic never keeps becomes
//      trusted through synthetic solo decodes alone, and the /stats
//      `probing` ledger records them. Cache tier: the probe flags are
//      inert — no ledger, no flip.
//   D  the migration seam honors --migrate-margin: a session bound to the
//      box that LOOKED fast relocates to the box that MEASURED fast once
//      the margin sustains past --migrate-dwell; with --migrate-margin 1
//      (feature disabled) the binding never moves.
//
// Choreography doctrine (test_tune_load): unique prompts defeat affinity
// except where a session is deliberately pinned. Occupancy of the other
// box is NEVER a paced stream — a loaded runner ends the stream mid-phase
// and the spill/park placement silently flips (both CI shapes we shipped
// through). The occupant is a request PARKED at a --hold mock: admission
// stays capped for as long as the phase needs, and the test releases it
// only when it is done being a wall. Non-stream mock completions are
// instant, so every sample lands in the k-bin the gauge honestly shows,
// and chat() waits for the Router gauge to settle (lease release trails
// the last byte) before answering. Ports kernel-assigned; nothing here
// goes near the live proxy.
#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <llmp/json/json.hpp>

#include "proc_env.hpp"

namespace {

using itest::LmpProc;
using itest::MockProc;
using itest::RawConn;
using llmp::json::Value;
using llmp::test::latency;
using llmp::test::wait_until;

std::string num(long long v) { return std::to_string(v); }

Value stats(uint16_t port) {
  RawConn c;
  REQUIRE_MSG(c.connect(port), "stats connect failed");
  REQUIRE(c.get("/stats"));
  REQUIRE(c.await_complete(latency(10000)));
  const auto parsed = llmp::json::parse(c.body());
  const auto* v = std::get_if<Value>(&parsed);
  REQUIRE(v != nullptr && v->is_object());
  return *v;
}

// One /stats read for the named backend (Null sentinel when absent).
Value row_of(uint16_t port, const std::string& be) {
  const Value st = stats(port);  // NAMED local: elems() views the temp's map
  for (const Value& b : st.at("backends").elems())
    if (b.at("name").as_string() == be) return b;
  return Value();
}

// perf.backends.<be> (Null when the perf model has nothing for it). The
// backends map is keyed by name (test_tune_load's bin readers agree).
Value perf_of(uint16_t port, const std::string& be) {
  const Value st = stats(port);
  if (!st.has("perf")) return Value();
  const Value& bs = st.at("perf").at("backends");
  if (!bs.has(be)) return Value();
  return bs.at(be);
}

int active_of(uint16_t port, const std::string& be) {
  const Value row = row_of(port, be);
  return row.is_null() ? -1 : static_cast<int>(row.at("active").as_int(-1));
}

int total_active(uint16_t port) {
  const Value st = stats(port);  // NAMED local (same view-lifetime rule)
  int n = 0;
  for (const Value& b : st.at("backends").elems())
    n += static_cast<int>(b.at("active").as_int(0));
  return n;
}

// One non-stream request to completion; returns the X-LLMP-Backend decision.
// "<= base", not "==": a parked window on another box can finish during the
// chat, and the honest gauge then sits BELOW the captured base — waiting for
// the exact number would chase a moment that is gone.
std::string chat(uint16_t port, const std::string& prompt) {
  RawConn c;
  REQUIRE_MSG(c.connect(port), "client connect failed");
  const int base = total_active(port);
  REQUIRE(c.post("/v1/chat/completions", mtest::chat_body(prompt, false)));
  REQUIRE_MSG(c.await_complete(latency(30000)), "chat did not complete");
  REQUIRE_MSG(c.status() == 200, "chat not 200");
  const std::string backend = c.header("X-LLMP-Backend");
  REQUIRE_MSG(wait_until([&] { return total_active(port) <= base; },
                          latency(10000)),
              "gauge never returned to pre-chat value");
  return backend;
}

// A fleet with --hold mocks parks EVERY request that reaches EITHER box,
// so a plain chat would never complete: this variant releases both control
// ports every slice until the response lands. (Warm chats through a held
// box, scoreboard cycles and the post-flip probes all ride it; releasing a
// mock that holds nothing is a no-op.)
std::string chat_releasing(uint16_t port, uint16_t ctrl_a, uint16_t ctrl_b,
                           const std::string& prompt) {
  RawConn c;
  REQUIRE_MSG(c.connect(port), "client connect failed");
  const int base = total_active(port);
  REQUIRE(c.post("/v1/chat/completions", mtest::chat_body(prompt, false)));
  const auto deadline = std::chrono::steady_clock::now() + latency(30000);
  while (!c.await_complete(std::chrono::milliseconds(200))) {
    for (const uint16_t ctrl : {ctrl_a, ctrl_b}) {
      RawConn r;
      if (r.connect(ctrl)) {
        REQUIRE(r.get("/control/release?n=all"));
        r.await_complete(latency(2000));
      }
    }
    if (std::chrono::steady_clock::now() > deadline)
      REQUIRE_MSG(false, "releasing chat never completed: " + prompt);
  }
  REQUIRE_MSG(c.status() == 200, "releasing chat not 200");
  const std::string backend = c.header("X-LLMP-Backend");
  REQUIRE_MSG(backend == "alpha" || backend == "beta", "chat without backend witness: " + backend);
  if (backend == "alpha")
    REQUIRE_MSG(wait_until([&] { return total_active(port) <= base; },
                            latency(10000)),
                "gauge never returned after releasing chat");
  else
    REQUIRE_MSG(wait_until([&] { return active_of(port, "beta") == 0; },
                            latency(10000)),
                "beta gauge never cleared");
  return backend;
}

// Park a non-stream request (send only — the open conn is what keeps
// llmp's active gauge, and thus the k̄ witness, up). The park's PLACE in
// the mock's release-oldest queue is its ARRIVAL order at the mock, which
// is NOT my POST order — llmp relays each conn on its own thread and they
// race. Anything indexed against the queue must confirm the park landed
// (wait_held) before posting the next one; the ubuntu CI flake was an
// overtaken hold whose release went to its neighbor and whose 10 s await
// honestly failed.
std::unique_ptr<RawConn> hold(uint16_t port, const std::string& prompt) {
  auto c = std::make_unique<RawConn>();
  REQUIRE_MSG(c->connect(port), "hold connect failed");
  REQUIRE(c->post("/v1/chat/completions", mtest::chat_body(prompt, false)));
  return c;
}

// The mock's PARK QUEUE, from its own mouth: requests parked right now,
// waiting on a release. (A released-but-still-draining request is already
// out of this queue, so a count of N means exactly N tickets sit in
// release-oldest order.)
int held_at(uint16_t ctrl) {
  RawConn r;
  if (!r.connect(ctrl)) return -1;
  if (!r.get("/control/state")) return -1;
  if (!r.await_complete(latency(2000))) return -1;
  const auto parsed = llmp::json::parse(r.body());
  const auto* v = std::get_if<Value>(&parsed);
  if (!v || !v->is_object()) return -1;
  return static_cast<int>(v->at("held_requests").as_int(-1));
}

void wait_held(uint16_t ctrl, int want) {
  REQUIRE_MSG(wait_until([&] { return held_at(ctrl) == want; }, latency(8000)),
              "mock park queue never reached " + num(want));
}

// Park a request on a --hold box and prove the Router admitted it — this
// is the WALL of the phase: the slot stays capped until release_all, no
// wall-clock deadline anywhere.
void park_window(uint16_t p, uint16_t /*ctrl*/, std::unique_ptr<RawConn>& w,
                 const std::string& prompt) {
  w = hold(p, prompt);
  REQUIRE_MSG(wait_until([&] { return active_of(p, "beta") == 1; }, latency(5000)),
              "the window park never went active on beta");
}

void release_one(uint16_t ctrl) {
  RawConn r;
  REQUIRE_MSG(r.connect(ctrl), "control connect failed");
  REQUIRE(r.get("/control/release"));
  REQUIRE(r.await_complete(latency(5000)));
  REQUIRE(r.status() == 200);
}

void release_all(uint16_t ctrl) {
  RawConn r;
  REQUIRE_MSG(r.connect(ctrl), "control connect failed");
  REQUIRE(r.get("/control/release?n=all"));
  REQUIRE(r.await_complete(latency(5000)));
  REQUIRE(r.status() == 200);
}

// ---- /stats readers for the M7 keys ----------------------------------------

// perf.backends.<be>.measured (Null when absent — the freeze witness).
Value measured_of(uint16_t port, const std::string& be) {
  const Value p = perf_of(port, be);
  if (p.is_null() || !p.has("measured")) return Value();
  return p.at("measured");
}

bool is_trusted(uint16_t port, const std::string& be) {
  const Value m = measured_of(port, be);
  return !m.is_null() && m.at("trusted").as_bool(false);
}

int64_t bin_samples_max(uint16_t port, const std::string& be) {
  const Value p = perf_of(port, be);
  int64_t n = 0;
  if (p.is_null()) return n;
  for (const Value& e : p.at("tps_by_k").elems())
    n = n > e.at("samples").as_int(0) ? n : e.at("samples").as_int(0);
  return n;
}

int64_t metrics_out(uint16_t port, const std::string& be) {
  const Value row = row_of(port, be);
  if (row.is_null() || !row.has("metrics")) return -1;
  return row.at("metrics").at("output_tokens").as_int(-1);
}

// ---- fleet ------------------------------------------------------------------

MockProc make_mock(const std::vector<std::string>& extra) {
  std::vector<std::string> a{"--port", "0", "--slots", "2"};
  for (const auto& e : extra) a.push_back(e);
  return MockProc{std::move(a)};
}

struct Fleet {
  // aslots/bslots are llmp's ADMISSION caps (the router hard-skips a capped
  // box — the deterministic spill lever). The mock's own --slots only has to
  // cover whatever actually arrives.
  Fleet(std::vector<std::string> aextra, std::vector<std::string> bextra,
        long ahint, long bhint, int aslots = 2, int bslots = 2)
      : alpha(make_mock(aextra)), beta(make_mock(bextra)) {
    REQUIRE_MSG(alpha.started() && beta.started(), "mockllama spawn failed");
    args = {"--port", "0", "--cache-reserve", "0",
            "--migrate-margin", "1",  // the seam is D's subject, not a here
            "--backend",
            "alpha=http://127.0.0.1:" + num(alpha.port()) +
                ",slots=" + num(aslots) + ",speed=" + num(ahint),
            "--backend",
            "beta=http://127.0.0.1:" + num(beta.port()) +
                ",slots=" + num(bslots) + ",speed=" + num(bhint)};
  }
  std::unique_ptr<LmpProc> boot(const std::vector<std::string>& extra) {
    std::vector<std::string> full = args;
    for (const auto& e : extra) full.push_back(e);
    auto p = std::make_unique<LmpProc>(full);
    REQUIRE_MSG(p->port() != 0, "llmp boot failed:\n" + p->log_contents());
    REQUIRE_MSG(itest::wait_backends_healthy(p->port(), latency(15000)),
                "backends never healthy:\n" + p->log_contents());
    return p;
  }
  MockProc alpha;
  MockProc beta;
  std::vector<std::string> args;
};

}  // namespace

// ---- A ----------------------------------------------------------------------

TEST(trust_gate_flips_before_hot_gate) {
  // alpha TRUTH 100 (flat), hint 30. beta TRUTH 50, hint 31, and HOT:
  // 22 instant 24-token completions (released through beta's hold one by
  // one) cross the v0.4 hot gate (20). Then one request PARKS at beta's
  // SINGLE admitted slot — no deadline, no re-arm — and eight instant
  // requests must spill to alpha. Eight k=1 samples sit BELOW the hot
  // gate (20) but ABOVE trust (n_eff >= 5).
  // Probes OFF: without them alpha's only witness is the spill traffic,
  // and the warm phase stays honest to the higher hint (a t=0 probe would
  // trust alpha before beta is even hot).
  Fleet f{{"--speed", "100", "--tokens", "24"},
          {"--speed", "50", "--tokens", "24", "--hold", "--control-port", "0"},
          30, 31, 2, 1};
  const std::unique_ptr<LmpProc> l =
      f.boot({"--tune", "measured", "--probe-interval", "inf"});
  const uint16_t p = l->port();
  const uint16_t ctrlb = f.beta.control_port();
  REQUIRE_MSG(ctrlb != 0, "beta control port never came up");

  for (int i = 1; i <= 22; ++i)
    CHECK_EQ_MSG(chat_releasing(p, 0, ctrlb, "warm beta" + num(i)), std::string("beta"),
                 "warm traffic fled the higher-hint box (turn " + num(i) + ")");
  REQUIRE_MSG(wait_until([&] { return bin_samples_max(p, "beta") >= 20; },
                          latency(10000)),
              "beta bin never crossed the hot gate");
  CHECK(measured_of(p, "alpha").is_null() ||
        !measured_of(p, "alpha").at("trusted").as_bool(false));

  std::unique_ptr<RawConn> window;
  park_window(p, ctrlb, window, "measured window");
  int spilled = 0;
  for (int i = 1; i <= 8; ++i)
    if (chat(p, "spill s" + num(i)) == "alpha") ++spilled;
  REQUIRE_MSG(spilled == 8, "beta was not admission-skipped (spills: " + num(spilled) + ")");

  REQUIRE_MSG(wait_until([&] { return is_trusted(p, "alpha"); }, latency(10000)),
              "spills never reached the trust gate: " +
                  llmp::json::dump(measured_of(p, "alpha")));
  const Value m = measured_of(p, "alpha");
  CHECK(m.at("n_eff").as_double(0) >= 5.0);
  // The posterior tracks the TRUTH (~100), not the hint (30). Not ±2: the
  // N(ln30) prior still drags a few percent after 8 samples (Kalman math,
  // §5.6) — the band that separates 100 from 30 is the claim.
  CHECK(m.at("level_tps").as_double(0) > 70.0);
  CHECK(m.at("level_tps").as_double(0) < 130.0);
  CHECK(bin_samples_max(p, "alpha") < 20);  // bins still COLD by the v0.4 gate

  release_all(ctrlb);
  REQUIRE_MSG(window->await_complete(latency(30000)), "the window park never completed");
  window.reset();
  REQUIRE_MSG(wait_until([&] { return total_active(p) == 0; }, latency(10000)),
              "gauge never cleared after the window release");

  // THE CLAIM: beta HOT at 50, alpha trusted-but-cold at ~100 -> measured
  // belief outranks the hot bin.
  CHECK_EQ_MSG(chat(p, "measured probe"), std::string("alpha"),
               "the trusted-but-cold box never won placement — THE FEATURE");
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

TEST(cache_tier_same_scenario_stays_hot) {
  // IDENTICAL choreography at tune=cache: alpha accumulates the same spill
  // samples but no belief exists — after the window releases, placement
  // obeys hot-vs-hint (beta 50 beats alpha 30), and no `measured` key ever
  // appears (the tier freeze).
  Fleet f{{"--speed", "100", "--tokens", "24"},
          {"--speed", "50", "--tokens", "24", "--hold", "--control-port", "0"},
          30, 31, 2, 1};
  const std::unique_ptr<LmpProc> l =
      f.boot({"--tune", "cache", "--probe-interval", "inf"});
  const uint16_t p = l->port();
  const uint16_t ctrlb = f.beta.control_port();
  REQUIRE_MSG(ctrlb != 0, "beta control port never came up (cache)");

  for (int i = 1; i <= 22; ++i) chat_releasing(p, 0, ctrlb, "warm beta c" + num(i));
  REQUIRE_MSG(wait_until([&] { return bin_samples_max(p, "beta") >= 20; },
                          latency(10000)),
              "beta bin never crossed the hot gate (cache tier)");

  std::unique_ptr<RawConn> window;
  park_window(p, ctrlb, window, "cache window");
  for (int i = 1; i <= 8; ++i) CHECK_EQ(chat(p, "spill c" + num(i)), std::string("alpha"));
  release_all(ctrlb);
  REQUIRE_MSG(window->await_complete(latency(30000)), "window park wedged (cache tier)");
  window.reset();
  REQUIRE_MSG(wait_until([&] { return total_active(p) == 0; }, latency(10000)),
              "gauge never cleared (cache tier)");

  CHECK(bin_samples_max(p, "alpha") < 20);  // no flip happened without hot bins
  CHECK(perf_of(p, "alpha").is_null() || !perf_of(p, "alpha").has("measured"));
  // beta mock holds EVERYTHING it is given, and the cache tier's honest
  // choice IS beta — so the probe through the held box releases as it goes.
  CHECK_EQ_MSG(chat_releasing(p, 0, ctrlb, "cache probe"), std::string("beta"),
               "cache tier grew the measured opinion it must not have");
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

// ---- B ----------------------------------------------------------------------

namespace {
// One scoreboard cycle against the held mock: release the OLDEST parked
// request (its tokens land in the vendor counters the NEXT poll reads),
// replace it with a fresh park so k̄ stays ≥ 1 through every poll window.
// Returns true once alpha's posterior reads trusted.
bool o2_cycle(uint16_t p, uint16_t ctrl,
              std::vector<std::unique_ptr<RawConn>>& held, int& released,
              int64_t& prev_out, int& cycle) {
  ++cycle;
  release_one(ctrl);
  REQUIRE(held[static_cast<size_t>(released)]->await_complete(latency(10000)));
  ++released;
  held.push_back(hold(p, "o2 hold" + num(released + 100)));
  // Confirm the replacement PARKED before the cycle can release again: the
  // queue index is arrival order (hold()'s note), and this cycle's release
  // must find this ticket at the front when its turn comes.
  wait_held(ctrl, static_cast<int>(held.size()) - released);
  // A poll can legitimately MISS the increment (release just after a read) —
  // that no-ops the cycle; the counters keep accruing for the next one.
  wait_until(
      [&] {
        const int64_t o = metrics_out(p, "alpha");
        if (o > prev_out) {
          prev_out = o;
          return true;
        }
        return false;
      },
      latency(9000));  // one --ui-backend-metrics-interval 5 s poll + slack
  return is_trusted(p, "alpha");
}
}  // namespace

TEST(o2_reaches_below_the_noise_gate) {
  // alpha answers 8-token completions — BELOW min_stream_tokens (20): no
  // O1 sample exists, tps_by_k stays empty forever. The scoreboard
  // (--metrics-count-load: the mock counts what it reports) is the ONLY
  // path to its rate. --load-curve reciprocal so llmp's unfitted 1/k
  // inversion is honest at any k̄ (perf.md §3). PARKING is admission-forced
  // and deadline-free: a request PARKED at the held beta mock caps its one
  // admitted slot until the test lets it go, so every hold lands on alpha
  // despite beta's higher hint — and the SAME hint gap (35 > 30) is what
  // makes the cache contrast pick beta at the end. Beta stays SLOW (40):
  // the flip must be 100-vs-slow, never two boxes that learned 100.
  // Probes off: alpha's only witness must be the scoreboard.
  Fleet f{{"--speed", "100", "--tokens", "8", "--slots", "4", "--hold",
           "--control-port", "0", "--metrics-shape", "strata",
           "--metrics-count-load", "--load-curve", "reciprocal"},
          {"--speed", "40", "--tokens", "24", "--hold", "--control-port", "0"},
          30, 35, 4, 1};
  const std::unique_ptr<LmpProc> l = f.boot(
      {"--tune", "measured", "--ui-backend-metrics",
       "--ui-backend-metrics-interval", "5", "--probe-interval", "inf",
       "--tick-interval", "0.2"});
  const uint16_t p = l->port();
  const uint16_t ctrl = f.alpha.control_port();
  const uint16_t ctrlb = f.beta.control_port();
  REQUIRE_MSG(ctrl != 0 && ctrlb != 0, "control ports never came up");

  std::unique_ptr<RawConn> window;
  park_window(p, ctrlb, window, "o2 window");

  REQUIRE_MSG(wait_until([&] { return metrics_out(p, "alpha") >= 0; },
                          latency(15000)),
              "metrics poller never read alpha (baseline)");
  int64_t prev_out = metrics_out(p, "alpha");

  std::vector<std::unique_ptr<RawConn>> held;
  for (int i = 1; i <= 3; ++i) {
    held.push_back(hold(p, "o2 hold" + num(i)));
    wait_held(ctrl, i);  // one park lands before the next POST: index == queue
  }
  REQUIRE_MSG(wait_until([&] { return active_of(p, "alpha") == 3; }, latency(5000)),
              "holds never went active on alpha");

  int released = 0, cycle = 0;
  bool trusted = false;
  while (!trusted && cycle < 12)
    trusted = o2_cycle(p, ctrl, held, released, prev_out, cycle);

  REQUIRE_MSG(trusted, "O2 never reopened trust after " + num(cycle) +
                           " cycles: " + llmp::json::dump(measured_of(p, "alpha")));
  // THE POINT: belief WITHOUT bins — every tps_by_k sample count is ZERO.
  CHECK_EQ(bin_samples_max(p, "alpha"), 0);
  const Value m = measured_of(p, "alpha");
  CHECK(m.at("level_tps").as_double(0) > 70.0);   // saw ~100, not the hint 30
  CHECK(m.at("level_tps").as_double(0) < 150.0);  // and not fantasy either

  release_all(ctrl);
  for (auto& h : held) h->await_complete(latency(10000));
  release_all(ctrlb);
  REQUIRE_MSG(window->await_complete(latency(30000)), "the window park never completed");
  window.reset();
  REQUIRE_MSG(wait_until([&] { return total_active(p) == 0; }, latency(10000)),
              "gauge never cleared after the releases");

  CHECK_EQ_MSG(chat_releasing(p, ctrl, ctrlb, "o2 probe"), std::string("alpha"),
               "the O2-fed box never won placement — THE FEATURE");
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

TEST(cache_tier_o2_scenario_teaches_nothing) {
  // Same held fleet, tune=cache: the holds complete, the vendor counters
  // move exactly as the measured tier would see them — but no belief
  // exists, placement obeys hints (beta 35 > alpha 30), no `measured` or
  // `probing` key ever appears.
  Fleet f{{"--speed", "100", "--tokens", "8", "--slots", "4", "--hold",
           "--control-port", "0", "--metrics-shape", "strata",
           "--metrics-count-load", "--load-curve", "reciprocal"},
          {"--speed", "40", "--tokens", "24", "--hold", "--control-port", "0"},
          30, 35, 4, 1};
  const std::unique_ptr<LmpProc> l = f.boot(
      {"--tune", "cache", "--ui-backend-metrics",
       "--ui-backend-metrics-interval", "5", "--probe-interval", "inf",
       "--tick-interval", "0.2"});
  const uint16_t p = l->port();
  const uint16_t ctrl = f.alpha.control_port();
  const uint16_t ctrlb = f.beta.control_port();
  REQUIRE_MSG(ctrl != 0 && ctrlb != 0, "control ports never came up (cache)");

  std::unique_ptr<RawConn> window;
  park_window(p, ctrlb, window, "o2 window c");

  std::vector<std::unique_ptr<RawConn>> held;
  for (int i = 1; i <= 3; ++i) {
    held.push_back(hold(p, "hold c" + num(i)));
    wait_held(ctrl, i);  // index == arrival-order queue (test B's note)
  }
  REQUIRE_MSG(wait_until([&] { return active_of(p, "alpha") == 3; }, latency(5000)),
              "holds never went active (cache contrast)");
  int64_t saw_metrics = -1;
  for (int i = 0; i < 4; ++i) {
    release_one(ctrl);
    REQUIRE(held[static_cast<size_t>(i)]->await_complete(latency(10000)));
    held.push_back(hold(p, "hold c" + num(i + 40)));  // keep the park topped
    wait_held(ctrl, 3);
    // The counters DID move — the data was there; only the tier reads it.
    wait_until([&] { return metrics_out(p, "alpha") >= 0; }, latency(9000));
    if (saw_metrics < 0) saw_metrics = metrics_out(p, "alpha");
  }
  CHECK(saw_metrics >= 0);
  release_all(ctrl);
  for (auto& h : held) h->await_complete(latency(10000));
  release_all(ctrlb);
  REQUIRE_MSG(window->await_complete(latency(30000)), "window park wedged (cache)");
  window.reset();
  REQUIRE_MSG(wait_until([&] { return total_active(p) == 0; }, latency(10000)),
              "gauge never cleared (cache contrast)");

  CHECK(perf_of(p, "alpha").is_null() || !perf_of(p, "alpha").has("measured"));
  CHECK(!row_of(p, "alpha").has("probing"));
  CHECK_EQ_MSG(chat_releasing(p, ctrl, ctrlb, "cache o2 probe"), std::string("beta"),
               "cache tier believed the O2 data it must not read");
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

// ---- C ----------------------------------------------------------------------

TEST(idle_probes_reopen_trust_on_a_box_no_one_picks) {
  // alpha's hint (30) sits far under its truth (100) and far under beta's
  // 60, so traffic never chooses it: probes are its only witness. (Hint 30
  // rather than an insulting 5 because ONE probe sample rides a prior of
  // weight 2.08 — the level lands ~79, and the flip must clear beta. The
  // N(ln hint) prior is spec, decision #39, not a bug to dodge.)
  // The FIRST idle tick asks (epoch = never attempted) and ONE clean k=1
  // probe sample already clears n_eff ≥ 5 — so no warm phase is
  // choreographed here: it would race a belief that exists within the
  // first tick. The claim is the ledger plus the flip: probes happened,
  // the posterior trusts them, and the under-hinted box wins placement.
  Fleet f{{"--speed", "100", "--tokens", "24"},
          {"--speed", "60", "--tokens", "24"},
          30, 60};
  const std::unique_ptr<LmpProc> l =
      f.boot({"--tune", "measured", "--probe-interval", "5", "--probe-tokens",
              "32", "--probe-timeout", "10", "--tick-interval", "0.5"});
  const uint16_t p = l->port();

  REQUIRE_MSG(wait_until(
                  [&] {
                    const Value row = row_of(p, "alpha");
                    return !row.at("probing").is_null() &&
                           row.at("probing").at("ok").as_int(0) >= 1 &&
                           is_trusted(p, "alpha");
                  },
                  latency(30000)),
              "probes never re-opened trust: " + llmp::json::dump(row_of(p, "alpha")));
  const Value row = row_of(p, "alpha");
  CHECK(row.at("probing").at("requests").as_int(0) >= 1);
  CHECK(row.at("probing").at("tokens").as_int(0) >= 32);
  // The ledger STOPS at the trust latch — probing an already-trusted box
  // would be paying tokens for an answer we already have.
  CHECK(row.at("probing").at("requests").as_int(0) <= 3);
  // 32-token probes clear the noise gate: they ride O1 into the bins.
  CHECK(bin_samples_max(p, "alpha") >= 1);
  const Value m = measured_of(p, "alpha");
  CHECK(m.at("level_tps").as_double(0) > 70.0);   // ~100, not the hint 30
  CHECK(m.at("level_tps").as_double(0) < 150.0);

  CHECK_EQ_MSG(chat(p, "probe flip"), std::string("alpha"),
               "probe-fed belief never won placement — THE FEATURE");
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

TEST(probe_flags_are_inert_below_measured) {
  // Same flags, tune=cache: no probe traffic (the ledger key stays ABSENT —
  // the view emits `probing` only once a request happened), and the
  // under-hinted box stays unknown and unchosen forever.
  Fleet f{{"--speed", "100", "--tokens", "24"},
          {"--speed", "60", "--tokens", "24"},
          30, 60};
  const std::unique_ptr<LmpProc> l =
      f.boot({"--tune", "cache", "--probe-interval", "5", "--probe-tokens",
              "32", "--probe-timeout", "10", "--tick-interval", "0.5"});
  const uint16_t p = l->port();

  for (int i = 1; i <= 4; ++i) chat(p, "warm beta p" + num(i));
  // The probe epoch means a measured tier would have ASKED on the first
  // idle tick; a few more ticks plus the chats' own time is the whole
  // window absence needs. (12 s flat was CI budget nobody spends twice.)
  std::this_thread::sleep_for(latency(3000));

  CHECK(!row_of(p, "alpha").has("probing"));
  CHECK_EQ(active_of(p, "alpha"), 0);
  CHECK_EQ(chat(p, "cache probe p"), std::string("beta"));
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

// ---- D ----------------------------------------------------------------------

namespace {
// Bind P to beta (hint 100), teach the fleet with unique prompts (beta
// goes hot at its truth 40; the leftovers land on alpha's hint-70 > beta's
// hot 40 and make alpha trusted at its truth 100), then hammer P and report
// whether/where the bound session moved. These two tests own the migration
// seam, so THEY re-arm it (the Fleet default is off).
bool drive_migration(uint16_t p, std::string& last_backend) {
  last_backend = chat(p, "session P bound");
  CHECK_EQ(last_backend, std::string("beta"));
  for (int i = 1; i <= 28; ++i) chat(p, "teach t" + num(i));
  REQUIRE_MSG(wait_until([&] { return is_trusted(p, "alpha"); }, latency(15000)),
              "alpha never became trusted from the leftovers: " +
                  llmp::json::dump(measured_of(p, "alpha")));
  for (int i = 0; i < 10; ++i) {
    const std::string b = chat(p, "session P bound");
    last_backend = b;
    if (b != "beta") return true;
    std::this_thread::sleep_for(latency(600));  // dwell pacing
  }
  return false;
}
}  // namespace

TEST(migration_moves_a_bound_session_at_sustained_margin) {
  Fleet f{{"--speed", "100", "--tokens", "24"},
          {"--speed", "40", "--tokens", "24"},
          70, 100};
  const std::unique_ptr<LmpProc> l =
      f.boot({"--tune", "measured", "--migrate-margin", "1.25",
              "--migrate-dwell", "1", "--migrate-cooldown", "0"});
  std::string last;
  const bool moved = drive_migration(l->port(), last);
  if (!moved)
    std::cout << "[ WHY ] bound session never relocated despite a sustained "
                 "2.5x margin — THE FEATURE (last saw " << last << ")\n";
  CHECK(moved);
  if (moved) CHECK_EQ(last, std::string("alpha"));
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

TEST(migrate_margin_disabled_never_moves_bindings) {
  // --migrate-margin 1.0 switches the whole migration feature OFF (Router
  // seam + policy gate): the same 2.5x world leaves the binding untouched.
  Fleet f{{"--speed", "100", "--tokens", "24"},
          {"--speed", "40", "--tokens", "24"},
          70, 100};
  const std::unique_ptr<LmpProc> l =
      f.boot({"--tune", "measured", "--migrate-margin", "1",
              "--migrate-dwell", "1", "--migrate-cooldown", "0"});
  std::string last;
  const bool moved = drive_migration(l->port(), last);
  CHECK_FALSE(moved);
  CHECK_EQ(last, std::string("beta"));
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

// tests/integration — test_tune_load (M6d, llmp-spec §7.1 load tier, plan
// §15): predicted-throughput placement against the two curve classes from
// decision #31, on the real binaries.
//
// The headline VISIBLE behavior change (plan §5): while a jaguar-class box
// (flat curve: every stream keeps the full rate) is busy, a NEW request
// still lands there when its measured tps@2 beats an idle taddy's rate —
// and the SAME scenario with tune=speed sends the request to the idle box.
// TEST A vs TEST B is that contrast, choreographed identically. TEST C is
// the reciprocal curve (taddy-class): tps@2 collapses to speed/2 and the
// new request moves off the busy box.
//
// Choreography (race-free): --tokens makes non-stream completions return
// instantly at the mock, so a stream:true request is the ONLY long occupant;
// instant stream:false probes admitted beside it sample at k=2 (round-half-
// up attribution is deterministic, perf.md §3). --tune-min-samples 3 makes
// bins hot inside one stream window. Hints are the COLD prior (load tier =
// exact v0.1.1 when cold), so the bootstrap probes ride hints and the
// post-hot probes carry the argument.
//
// Invariants pinned along the way: unique prompts ⇒ no affinity pins and no
// hit bytes (--cache-reserve 0 kills the warm penalty too) — placement is
// pure arithmetic; queue term never engages (nothing ever queues).
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <memory>
#include <string>
#include <vector>

namespace {

using namespace itest;

std::string num(long v) { return std::to_string(v); }

std::string body(const std::string& content, bool stream) {
  return std::string("{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\","
                     "\"content\":\"") +
         content + "\"}],\"stream\":" + (stream ? "true" : "false") + "}";
}

int total_active(uint16_t port) {
  const Value st = stats(port);
  int n = 0;
  for (const Value& b : st.at("backends").elems())
    n += static_cast<int>(b.at("active").as_int(0));
  return n;
}

// One request to completion; returns the X-LLMP-Backend placement decision.
// Streamed bodies are fully drained (no abort noise). Blocks until the ROUTER
// count returns to its PRE-chat value: lease release trails the last response
// byte by microseconds, and Linux loopback re-admits inside that tail — the
// next sample would honestly land in the k+1 bin and skew the k-bin hot
// choreography this file pins (see test_perf_observations). Waiting for the
// PRE-chat count (not 0) keeps the busy-phase probes, which legitimately ride
// a parked stream's slot, working too.
// Bounded await with a pending timeline (run 46177940938 macOS shape): a
// completed-chat witness is BLIND to a request that never completes — that
// kill had zero FAIL lines AND zero SLOW lines: the first chat's await sat
// its entire budget. Await in latency()-scaled slices and name the request
// on each slice expiry, so a wedged run's dump reads as a timeline: which
// chat, how long, where it stopped. Pure witness — the caller's REQUIRE
// still owns the verdict. RawConn state lives in members, so re-issuing
// await_complete resumes exactly where the last slice stopped.
bool await_witnessed(RawConn& c, const std::string& what) {
  const auto t0 = std::chrono::steady_clock::now();
  const auto budget = latency(30000);
  const auto slice = latency(4000);
  for (;;) {
    const auto el = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0);
    if (el >= budget) return c.done();  // exhausted; REQUIRE reports
    if (c.await_complete(std::min(slice, budget - el))) return true;
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0);
    std::cout << "[ PENDING ] chat \"" << what << "\" awaiting "
              << static_cast<double>(now.count()) / 1000.0 << " s\n";
  }
}

std::string chat(uint16_t port, const std::string& prompt, bool stream = false) {
  const auto t0 = std::chrono::steady_clock::now();
  RawConn c;
  REQUIRE_MSG(c.connect(port), "client connect failed");
  const int base = total_active(port);
  REQUIRE(c.post("/v1/chat/completions", body(prompt, stream)));
  REQUIRE_MSG(await_witnessed(c, prompt), "request did not complete");
  REQUIRE_MSG(c.status() == 200, "chat not 200");
  const std::string backend = c.header("X-LLMP-Backend");
  std::string seen;  // context-on-failure (test_console_output doctrine)
  REQUIRE_MSG(wait_until(
                  [&] {
                    const Value st = stats(port);
                    seen = llmp::json::dump(st);
                    int n = 0;
                    for (const Value& b : st.at("backends").elems())
                      n += static_cast<int>(b.at("active").as_int(0));
                    return n == base;
                  },
                  latency(5000)),
              "router never returned to pre-chat load (" + std::to_string(base) +
                  "); last /stats: " + seen);
  // Completion witness (run 46177940938): the Ubuntu tune_load kill had a
  // live trace, no expired waits, and tens-of-seconds chats — a slow-live
  // regime no cap or FAIL line reports. Healthy spans are ~10 ms (mockllama
  // paces STREAMS; the buffered path answers immediately), so latency(2000)
  // — 8-16 s on the CI slacks — sits far above healthy and far under the
  // crawl: silent on keeping-up hosts (verified), fires on any chat a
  // contended runner drags. [ PENDING ] above covers never-completes.
  const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t0);
  if (dt > latency(2000))
    std::cout << "[ SLOW ] chat \"" << prompt << "\" completed in "
              << static_cast<double>(dt.count()) / 1000.0 << " s\n";
  return backend;
}

int active_of(uint16_t port, const std::string& be) {
  const Value st = stats(port);
  const Value& arr = st.at("backends");
  for (size_t i = 0; i < arr.size(); ++i)
    if (arr.at(i).at("name").as_string("") == be)
      return static_cast<int>(arr.at(i).at("active").as_int(-1));
  return -1;
}

bool bin_hot_k(uint16_t port, const std::string& be, int k, int64_t min_samples) {
  return wait_until(
      [&] {
        const Value st = stats(port);
        if (!st.has("perf")) return false;
        const Value& bs = st.at("perf").at("backends");
        if (!bs.has(be)) return false;
        const Value& arr = bs.at(be).at("tps_by_k");
        if (!arr.is_array()) return false;
        for (size_t i = 0; i < arr.size(); ++i) {
          const Value& e = arr.at(i);
          if (e.at("k").as_int(0) == k)
            return e.at("hot").as_bool(false) &&
                   e.at("samples").as_int(0) >= min_samples;
        }
        return false;
      },
      latency(15000));
}

double bin_tps_k(uint16_t port, const std::string& be, int k) {
  const Value st = stats(port);
  const Value& arr = st.at("perf").at("backends").at(be).at("tps_by_k");
  for (size_t i = 0; i < arr.size(); ++i)
    if (arr.at(i).at("k").as_int(0) == k) return arr.at(i).at("tps").as_double(-1.0);
  return -1.0;
}

// Shared two-mock fleet; hints are the operator's (possibly lying) priors.
struct Fleet {
  static MockProc make_mock(double speed, int tokens, const char* curve) {
    std::vector<std::string> a{"--port", "0", "--slots", "2", "--speed",
                               num(static_cast<long>(speed)), "--tokens", num(tokens)};
    if (curve != nullptr) {
      a.emplace_back("--load-curve");
      a.emplace_back(curve);
    }
    return MockProc{std::move(a)};
  }
  Fleet(double aspeed, int atokens, const char* curve, double hint_a,
        double bspeed, double hint_b)
      : alpha(make_mock(aspeed, atokens, curve)), beta(make_mock(bspeed, 30, nullptr)) {
    REQUIRE_MSG(alpha.started() && beta.started(), "mockllama spawn failed");
    args = {"--port",
            "0",
            "--backend",
            "alpha=http://127.0.0.1:" + num(alpha.port()) + ",slots=2,speed=" +
                num(static_cast<long>(hint_a)),
            "--backend",
            "beta=http://127.0.0.1:" + num(beta.port()) + ",slots=2,speed=" +
                num(static_cast<long>(hint_b)),
            "--cache-reserve", "0"};
  }
  std::unique_ptr<LmpProc> boot(const std::vector<std::string>& extra) {
    std::vector<std::string> full = args;
    for (const auto& e : extra) full.push_back(e);
    auto p = std::make_unique<LmpProc>(full);
    REQUIRE_MSG(p->port() != 0, "llmp boot failed:\n" + p->log_contents());
    REQUIRE_MSG(wait_backends_healthy(p->port(), latency(15000)),
                "backends never healthy:\n" + p->log_contents());
    return p;
  }
  MockProc alpha;
  MockProc beta;
  std::vector<std::string> args;
};

}  // namespace

TEST(load_tier_busy_flat_box_beats_idle_taddy) {
  // Jaguar-class alpha: hint 140, REAL 200 t/s flat (--load-curve default).
  // Beta: honest-looking 60. Load tier on.
  Fleet f{200.0, 200, nullptr, 140.0, 60.0, 60.0};
  const std::unique_ptr<LmpProc> llmp =
      f.boot({"--tune", "load", "--tune-min-samples", "3"});
  const uint16_t p = llmp->port();

  for (int i = 1; i <= 3; ++i)
    CHECK_EQ(chat(p, "warm turn a" + num(i)), std::string("alpha"));
  REQUIRE_MSG(bin_hot_k(p, "alpha", 1, 3), "alpha bin1 never hot");

  // Occupy alpha with one long stream, then probe. While the stream decodes
  // (alpha active=1), a new request must STILL go to alpha: its measured
  // tps@2 == 200 (flat curve keeps the full per-stream rate) vs beta's 60.
  // The bootstrap probes ride the cold prior (140/2 = 70 > 60); the fourth
  // rides the HOT bin2 — the identical answer, now measured truth.
  RawConn s;
  REQUIRE(s.connect(p));
  REQUIRE(s.post("/v1/chat/completions", body("stream window long run", true)));
  REQUIRE_MSG(wait_until([&] { return active_of(p, "alpha") >= 1; }, latency(5000)),
              "stream never went active on alpha");
  for (int i = 1; i <= 4; ++i) {
    CHECK_EQ_MSG(chat(p, "load probe b" + num(i)), std::string("alpha"),
                 "load tier fled the busy flat-curve box (probe " + std::to_string(i) +
                     ") — THE FEATURE");
  }
  REQUIRE(s.await_complete(latency(30000)));  // drain the window stream

  REQUIRE_MSG(bin_hot_k(p, "alpha", 2, 3), "alpha bin2 never hot");
  CHECK_EQ(bin_tps_k(p, "alpha", 2), 200.0);  // FLAT: full rate @ k=2
  CHECK_EQ(llmp->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

TEST(speed_tier_hates_the_busy_box_same_scenario) {
  // Contrast (decision #31 rationale): IDENTICAL choreography at tune=speed.
  // alpha measures 80 t/s at k=1; the speed tier divides by (active+1)
  // regardless ⇒ 80/2 = 40 < 60 ⇒ the new request goes to the IDLE box —
  // exactly the v0.1.x shape, and exactly what the load tier above refutes.
  Fleet f{80.0, 60, nullptr, 140.0, 60.0, 60.0};
  const std::unique_ptr<LmpProc> llmp =
      f.boot({"--tune", "speed", "--tune-min-samples", "3"});
  const uint16_t p = llmp->port();

  for (int i = 1; i <= 3; ++i)
    CHECK_EQ(chat(p, "warm turn c" + num(i)), std::string("alpha"));
  REQUIRE_MSG(bin_hot_k(p, "alpha", 1, 3), "alpha bin1 never hot");

  RawConn s;
  REQUIRE(s.connect(p));
  REQUIRE(s.post("/v1/chat/completions", body("stream window speed run", true)));
  REQUIRE_MSG(wait_until([&] { return active_of(p, "alpha") >= 1; }, latency(5000)),
              "stream never went active on alpha");
  for (int i = 1; i <= 3; ++i) {
    CHECK_EQ_MSG(chat(p, "speed probe d" + num(i)), std::string("beta"),
                 "speed tier did not spread to the idle box (probe " +
                     std::to_string(i) + ")");
  }
  REQUIRE(s.await_complete(latency(30000)));
  CHECK_EQ(llmp->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

TEST(load_tier_reciprocal_collapse_moves_traffic) {
  // Taddy-class alpha: hint 200, REAL 100 but --load-curve reciprocal — the
  // reported per-stream rate halves at k=2. Bootstrap probes ride the cold
  // prior (200/2 beats 60) and fill bin2 with the COLLAPSED 50; the probe
  // after the bin goes hot sees 50 (+prefill) < 60 and moves to beta. The
  // box itself is never slower per request at k=1 — the curve is what
  // prices congestion, per decision #31.
  Fleet f{100.0, 300, "reciprocal", 200.0, 60.0, 60.0};
  const std::unique_ptr<LmpProc> llmp =
      f.boot({"--tune", "load", "--tune-min-samples", "3"});
  const uint16_t p = llmp->port();

  for (int i = 1; i <= 3; ++i)
    CHECK_EQ(chat(p, "warm turn e" + num(i)), std::string("alpha"));
  REQUIRE_MSG(bin_hot_k(p, "alpha", 1, 3), "alpha bin1 never hot");
  CHECK_EQ(bin_tps_k(p, "alpha", 1), 100.0);  // reciprocal at k=1 == --speed

  RawConn s;
  REQUIRE(s.connect(p));
  REQUIRE(s.post("/v1/chat/completions", body("stream window reciprocal", true)));
  REQUIRE_MSG(wait_until([&] { return active_of(p, "alpha") >= 1; }, latency(5000)),
              "stream never went active on alpha");
  for (int i = 1; i <= 3; ++i)  // cold-prior bootstrap ⇒ alpha, bin2 fills @k=2
    CHECK_EQ(chat(p, "recip probe f" + num(i)), std::string("alpha"));
  REQUIRE_MSG(bin_hot_k(p, "alpha", 2, 3), "alpha bin2 never hot");
  CHECK_EQ(bin_tps_k(p, "alpha", 2), 50.0);  // speed/k: the collapse, measured
  CHECK_EQ_MSG(chat(p, "recip probe g4"), std::string("beta"),
               "load tier ignored the reciprocal collapse");
  REQUIRE(s.await_complete(latency(30000)));
  CHECK_EQ(llmp->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

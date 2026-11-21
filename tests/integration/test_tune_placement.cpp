// tests/integration — test_tune_placement (M6c, self-tuning.md §5, decision
// #35): the speed tier against a LYING hint, on the real binaries.
//
// Topology: "alpha" advertises speed=100 but its mock actually decodes at 40;
// "beta" advertises 50 and really does 60. The cold route (hint prior — the
// exact v0.1.1 formula) picks alpha; once alpha's k=1 bin goes hot the
// measured 40 < beta's hint 50 and placement FLIPS to beta; beta then measures
// 60 > 40 and keeps the traffic. --tune-min-samples 3 replaces the 20-sample
// default purely so the flip arrives within a handful of requests.
//
// Pinned here:
//   * observe tier is routing-inert: alpha stays hot at 40 < 50 — the exact
//     flip condition — yet every request still follows the hint (the data
//     changes nothing but its own visibility);
//   * speed tier: cold ⇒ hint (identical to off/observe); hot measured value
//     replaces ONLY the prior (formula shape verified by the ratios below —
//     placement matches speed/(active+1) arithmetic on the MEASURED number);
//   * beta needs no samples to win: hint-vs-measurement comparison is enough
//     (exploration is a property of the objective, not a scheduler);
//   * every request streams through affinity-unique prompts — placement is
//     purely score-driven (no session pins), warm penalty disabled via
//     --cache-reserve 0 so the arithmetic is exactly hint|measured over 1.
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <memory>
#include <string>
#include <vector>

namespace {

using namespace itest;

std::string body(const std::string& content) {
  return std::string("{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\","
                     "\"content\":\"") +
         content + "\"}],\"stream\":false}";
}

// One buffered chat; returns the X-LLMP-Backend placement decision. Blocks
// until the ROUTER is idle too: lease release trails the last response byte
// by microseconds, and Linux loopback will re-admit inside that tail — the
// next sample would then honestly land in the k=2 bin and skew the k=1
// hot-gate/flip choreography this file pins (see test_perf_observations).
std::string chat(uint16_t port, const std::string& prompt) {
  RawConn c;
  REQUIRE_MSG(c.connect(port), "client connect failed");
  REQUIRE(c.post("/v1/chat/completions", body(prompt)));
  REQUIRE_MSG(c.await_complete(latency(30000)), "request did not complete");
  REQUIRE_MSG(c.status() == 200, "chat not 200");
  const std::string backend = c.header("X-LLMP-Backend");
  std::string seen;  // context-on-failure (test_console_output doctrine)
  REQUIRE_MSG(wait_until(
                  [&] {
                    const Value st = stats(port);
                    seen = llmp::json::dump(st);
                    for (const Value& b : st.at("backends").elems())
                      if (b.at("active").as_int(-1) != 0) return false;
                    return true;
                  },
                  latency(5000)),
              "router never went idle after chat; last /stats: " + seen);
  return backend;
}

// The k=1 bin exists, is hot, and carries >= min_samples.
bool bin_hot(uint16_t port, const std::string& be, int64_t min_samples) {
  return wait_until(
      [&] {
        const Value st = stats(port);
        if (!st.has("perf")) return false;
        const Value& bs = st.at("perf").at("backends");
        if (!bs.has(be)) return false;
        const Value& arr = bs.at(be).at("tps_by_k");
        if (!arr.is_array() || arr.size() < 1) return false;
        const Value& bin = arr.at(size_t{0});
        return bin.at("hot").as_bool(false) &&
               bin.at("samples").as_int(0) >= min_samples;
      },
      latency(15000));
}

double bin_tps(uint16_t port, const std::string& be) {
  const Value st = stats(port);
  const Value& arr = st.at("perf").at("backends").at(be).at("tps_by_k");
  return arr.at(size_t{0}).at("tps").as_double(-1.0);
}

// The shared two-mock fleet. alpha: hint 100, real 40. beta: hint 50, real 60.
// --cache-reserve 0 keeps warm-penalty noise out of the arithmetic.
struct Fleet {
  Fleet() {
    REQUIRE_MSG(alpha.started() && beta.started(), "mockllama spawn failed");
    args = {"--port", "0",
            "--backend",
            "alpha=http://127.0.0.1:" + std::to_string(alpha.port()) +
                ",slots=2,speed=100",
            "--backend",
            "beta=http://127.0.0.1:" + std::to_string(beta.port()) +
                ",slots=2,speed=50",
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
  MockProc alpha{{"--port", "0", "--slots", "2", "--speed", "40", "--tokens", "30"}};
  MockProc beta{{"--port", "0", "--slots", "2", "--speed", "60", "--tokens", "30"}};
  std::vector<std::string> args;
};

}  // namespace

TEST(observe_tier_is_routing_inert) {
  Fleet f;
  const std::unique_ptr<LmpProc> llmp =
      f.boot({"--tune", "observe", "--tune-min-samples", "3"});

  // Six unique-prompt requests: alpha wins on hints (100 > 50) and KEEPS
  // winning after its bin goes hot at 40 — observe computes but never chooses.
  for (int i = 1; i <= 6; ++i)
    CHECK_EQ_MSG(chat(llmp->port(), "observe probe " + std::to_string(i)),
                 std::string("alpha"),
                 "observe tier moved traffic (i=" + std::to_string(i) + ")");

  REQUIRE_MSG(bin_hot(llmp->port(), "alpha", 3),
              "alpha bin never went hot:\n" + llmp->log_contents());
  CHECK_EQ(bin_tps(llmp->port(), "alpha"), 40.0);  // the upstream-reported truth
  {  // beta saw zero traffic ⇒ no entry at all (no hint-only placeholders)
    const Value st = stats(llmp->port());
    CHECK_FALSE(st.at("perf").at("backends").has("beta"));
  }
  CHECK_EQ(llmp->terminate(), 0);
}

TEST(speed_tier_flips_to_measured_truth) {
  Fleet f;
  const std::unique_ptr<LmpProc> llmp =
      f.boot({"--tune", "speed", "--tune-min-samples", "3"});

  // Cold phase: the hint prior — exact v0.1.1 behavior ⇒ alpha (100 > 50).
  for (int i = 1; i <= 3; ++i) {
    CHECK_EQ_MSG(chat(llmp->port(), "speed probe a" + std::to_string(i)),
                 std::string("alpha"),
                 "cold placement did not follow the hint (i=" + std::to_string(i) + ")");
  }
  REQUIRE_MSG(bin_hot(llmp->port(), "alpha", 3),
              "alpha bin never went hot:\n" + llmp->log_contents());
  CHECK_EQ(bin_tps(llmp->port(), "alpha"), 40.0);

  // Flip: measured alpha (40) < beta's hint (50) ⇒ placement moves WITHOUT
  // beta ever having been measured. Then it stays: beta keeps winning on hint
  // until hot, then outright (60 > 40).
  for (int i = 1; i <= 5; ++i) {
    CHECK_EQ_MSG(chat(llmp->port(), "speed probe b" + std::to_string(i)),
                 std::string("beta"),
                 "speed tier kept traffic on the box measuring worse (i=" +
                     std::to_string(i) + ")");
  }
  REQUIRE_MSG(bin_hot(llmp->port(), "beta", 3),
              "beta bin never went hot:\n" + llmp->log_contents());
  CHECK_EQ(bin_tps(llmp->port(), "beta"), 60.0);
  CHECK_EQ(chat(llmp->port(), "speed probe steady state"), std::string("beta"));
  CHECK_EQ(llmp->terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

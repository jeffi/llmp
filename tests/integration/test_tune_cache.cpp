// tests/integration — test_tune_cache (M6e, llmp-spec §7.1 cache tier, plan
// §5/§17, decision #37): the binary warm penalty replaced by measured
// arithmetic on the ONLY Router path where a warm-held box is actually
// scored — the bound-overflow spill (a session bound to a full backend
// choosing among candidates, some of them another session's warm box).
//
// Fleet: alpha hint 75 (occupant target, slots=1), beta hint 70 (idle,
// COLD stats — its prefill never gets priced), gamma hint 90 mock 200
// (warmed by three C-conversation turns: tps@1 and prefill bins go hot,
// and its warm_holder is a foreign session by the time B arrives).
//
// Choreography (identical in both tiers; one fresh process each):
//   C1..C3 conversation turns -> alpha-less, gamma-direct (hint then chain
//   hits; growing suffixes keep resolve unambiguous, §6.2 deepest-chain) —
//   gamma bins hot, holder foreign;
//   A = long stream -> alpha (pure cold priors 75 > 70), binding A;
//   B = request sharing A's 1 KB prefix -> resolves to alpha, alpha FULL
//   => spill scores {beta, gamma}:
//     tune=load:  gamma = 300/(300/200 + uncached/200) × 0.25 ≈ 23.7
//                 vs beta pure prior 70            => "beta"  (penalty rules)
//     tune=cache: same 23.7 / 0.25 ≈ 94.9 > 70     => "gamma" (arithmetic —
//                 the request was evicted by capacity, not contesting a
//                 reservation, and gamma's stay-warm congestion is measured)
// Prefill honesty along the way: B pays full prefill on both candidates
// (its cached prefix lives only on alpha), yet the arithmetic still favors
// the fast warm box — the stay-warm vs move comparison the plan asks for.
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <memory>
#include <string>
#include <vector>

namespace {

using namespace itest;

// >1024 B of shared canonical prefix (chain block boundary, §6.2). Content
// framing adds ~60 B before it, keeping the shared span past byte 1024 of
// the canonical form.
std::string shared_base(std::string_view tag) {
  std::string s(tag);
  while (s.size() < 1300) s += " shared prompt segment for checkpoint hits.";
  return s.substr(0, 1300);
}

std::string body(const std::string& content, bool stream) {
  return std::string("{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\","
                     "\"content\":\"") +
         content + "\"}],\"stream\":" + (stream ? "true" : "false") + "}";
}

// Bounded await with a pending timeline — see test_tune_load.cpp::
// await_witnessed; prompts here are KB-scale so lines report size, not text.
bool await_witnessed(RawConn& c, size_t size) {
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
    std::cout << "[ PENDING ] chat (" << size << " B) awaiting "
              << static_cast<double>(now.count()) / 1000.0 << " s\n";
  }
}

std::string chat(uint16_t port, const std::string& content, bool stream = false) {
  const auto t0 = std::chrono::steady_clock::now();
  RawConn c;
  REQUIRE_MSG(c.connect(port), "client connect failed");
  REQUIRE(c.post("/v1/chat/completions", body(content, stream)));
  REQUIRE_MSG(await_witnessed(c, content.size()), "request did not complete");
  REQUIRE_MSG(c.status() == 200, "chat not 200");
  // Completion witness, same as test_tune_load::chat (healthy ~10 ms
  // buffered spans; latency(2000) fires only on contended drags).
  const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t0);
  if (dt > latency(2000))
    std::cout << "[ SLOW ] chat (" << content.size() << " B) completed in "
              << static_cast<double>(dt.count()) / 1000.0 << " s\n";
  return c.header("X-LLMP-Backend");
}

int active_of(uint16_t port, const std::string& be) {
  const Value st = stats(port);
  const Value& arr = st.at("backends");
  for (size_t i = 0; i < arr.size(); ++i)
    if (arr.at(i).at("name").as_string("") == be)
      return static_cast<int>(arr.at(i).at("active").as_int(-1));
  return -1;
}

bool bin_hot_k(uint16_t port, const std::string& be, int k) {
  const Value st = stats(port);
  if (!st.has("perf") || !st.at("perf").at("backends").has(be)) return false;
  const Value& arr = st.at("perf").at("backends").at(be).at("tps_by_k");
  if (!arr.is_array()) return false;
  for (size_t i = 0; i < arr.size(); ++i)
    if (arr.at(i).at("k").as_int(0) == k) return arr.at(i).at("hot").as_bool(false);
  return false;
}

struct Fleet {
  Fleet()
      : alpha{{"--port", "0", "--slots", "1", "--speed", "60", "--tokens", "300"}},
        beta{{"--port", "0", "--slots", "2", "--speed", "60", "--tokens", "300"}},
        gamma{{"--port", "0", "--slots", "2", "--speed", "200", "--tokens", "300"}} {
    REQUIRE_MSG(alpha.started() && beta.started() && gamma.started(),
                "mockllama spawn failed");
    args = {"--port", "0", "--bound-full-policy", "spill",
            "--backend", "alpha=http://127.0.0.1:" + std::to_string(alpha.port()) + ",slots=1,speed=75",
            "--backend", "beta=http://127.0.0.1:" + std::to_string(beta.port()) + ",slots=2,speed=70",
            "--backend", "gamma=http://127.0.0.1:" + std::to_string(gamma.port()) + ",slots=2,speed=90"};
  }
  std::unique_ptr<LmpProc> boot(const std::string& tier) {
    std::vector<std::string> full = args;
    full.emplace_back("--tune");
    full.push_back(tier);
    full.emplace_back("--tune-min-samples");
    full.emplace_back("3");
    auto p = std::make_unique<LmpProc>(full);
    REQUIRE_MSG(p->port() != 0, "llmp boot failed:\n" + p->log_contents());
    REQUIRE_MSG(wait_backends_healthy(p->port(), latency(15000)),
                "backends never healthy:\n" + p->log_contents());
    return p;
  }
  MockProc alpha, beta, gamma;
  std::vector<std::string> args;
};

// Warm gamma (foreign-held, hot bins) + occupy/bind alpha, then place B on
// the spill. Returns B's backend. Shared by both tiers — ONLY --tune differs.
std::string run_scenario(const uint16_t p) {
  // C conversation (own base, growing suffixes → unambiguous deepest chain).
  const std::string cbase = shared_base("conversation cccc ");
  for (int i = 1; i <= 3; ++i)
    CHECK_EQ_MSG(chat(p, cbase + "turn " + std::to_string(i) + " " +
                          std::string(static_cast<size_t>(600 * i),
                                      static_cast<char>('x' + i))),
                 std::string("gamma"), "warmup C" + std::to_string(i));
  REQUIRE_MSG(wait_until([&] { return bin_hot_k(p, "gamma", 1); }, latency(15000)),
              "gamma bins never hot");

  // A occupies alpha (slots=1) with a 5 s stream and OWNS the prefix B hits.
  const std::string abase = shared_base("conversation aaaa ");
  RawConn s;
  REQUIRE(s.connect(p));
  REQUIRE(s.post("/v1/chat/completions",
                 body(abase + std::string(1400, 'z'), true)));
  REQUIRE_MSG(wait_until([&] { return active_of(p, "alpha") >= 1; }, latency(5000)),
              "A never went active on alpha");

  // B: shares A's first 1200 chars (chain hit -> bound to alpha) with a
  // fresh tail (fresh session), alpha full -> the spill decision.
  const std::string placed =
      chat(p, abase.substr(0, 1200) + " unique probe tail");
  REQUIRE(s.await_complete(latency(30000)));  // drain A before shutdown
  return placed;
}

}  // namespace

TEST(load_tier_keeps_the_binary_penalty_on_spill) {
  Fleet f;
  const std::unique_ptr<LmpProc> llmp = f.boot("load");
  CHECK_EQ_MSG(run_scenario(llmp->port()), std::string("beta"),
               "load tier must price gamma with the ×0.25 warm penalty");
  CHECK_EQ(llmp->terminate(), 0);
}

TEST(cache_tier_arithmetic_overrides_the_penalty) {
  Fleet f;
  const std::unique_ptr<LmpProc> llmp = f.boot("cache");
  CHECK_EQ_MSG(run_scenario(llmp->port()), std::string("gamma"),
               "cache tier must let measured arithmetic beat the penalty "
               "for a capacity-evicted (bound-overflow) request");
  CHECK_EQ(llmp->terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

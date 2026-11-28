// tests/integration — app-integration §3 test_smoke_bench (M5, informational,
// NON-GATING): loopback llmp-vs-direct overhead on ~50 plain completions
// plus a short SSE passthrough throughput figure. The numbers are PRINTED
// for the v2 headroom record (llmp-spec §11 M5); the only assertion is a
// gross bound — p99 per-request ADDED overhead < 5 ms × test::latency slack
// — chosen to stay CI-quiet even under ASan + parallel ctest. If even that
// gross bound ever proves flaky, downgrade to 50 ms × slack with a NOTE
// (still non-gating) — see the M5a run report for the observed figures.
//
// Method (single thread, keep-alive connections, interleaved A/B/A/B so
// machine drift hits both paths equally): each round sends the same fresh
// body DIRECT to the mock, then THROUGH llmp; added = t_through − t_direct.
// Both paths terminate at full response framing (CL satisfied / [DONE]).
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace itest;

using Clock = std::chrono::steady_clock;

inline long long ms_since(Clock::time_point t0) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
}

std::string chat_body(int i, bool stream) {
  return "{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\",\"content\":\"smoke "
         "bench " +
         std::to_string(i) + "\"}],\"stream\":" + (stream ? "true" : "false") + "}";
}

// One full request/response on the given connection; returns wall ms.
// One full request/response on the given connection; returns wall ms.
// Keep-alive protocol: next_response() BEFORE the next post (resets framing
// state — awaiting with a stale framing_done_ returns instantly and lets
// response bytes pile up across requests, which is what originally broke
// this bench).
long long timed_round(RawConn& c, const std::string& body) {
  const auto t0 = Clock::now();
  c.next_response();
  REQUIRE(c.post("/v1/chat/completions", body));
  REQUIRE(c.await_complete(latency(15000)));
  REQUIRE(c.status() == 200);
  return ms_since(t0);
}

inline double percentile(std::vector<long long> v, double q) {
  std::sort(v.begin(), v.end());
  if (v.empty()) return 0.0;
  size_t idx = static_cast<size_t>(q * static_cast<double>(v.size() - 1) + 0.5);
  idx = std::min(idx, v.size() - 1);
  return static_cast<double>(v[idx]);
}

}  // namespace

TEST(smoke_bench_overhead_and_sse) {
  constexpr int kN = 50;

  MockProc solo{{"--port", "0", "--slots", "2", "--speed", "5000", "--tokens", "200"}};
  REQUIRE_MSG(solo.started(), "mockllama spawn failed");

  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "solo=http://127.0.0.1:" + std::to_string(solo.port()) + ",slots=2,speed=1",
      "--status-interval", "0"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);
  REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
              "backend never came UP:\n" + llmp->log_contents());

  RawConn direct, proxied;
  REQUIRE(direct.connect(solo.port()));
  REQUIRE(proxied.connect(llmp->port()));

  // Warmup (pooling, code paths) — discarded.
  for (int i = 0; i < 3; ++i) {
    timed_round(direct, chat_body(1000 + i, false));
    timed_round(proxied, chat_body(2000 + i, false));
  }

  std::vector<long long> d_ms, p_ms, add_ms;
  for (int i = 0; i < kN; ++i) {
    const long long d = timed_round(direct, chat_body(i, false));
    const long long p = timed_round(proxied, chat_body(10000 + i, false));
    d_ms.push_back(d);
    p_ms.push_back(p);
    add_ms.push_back(p - d);
  }

  // ---- SSE passthrough: 200 tokens at 5000 tok/s, direct vs through.
  auto sse_throughput = [](RawConn& c, const std::string& body) -> double {
    const auto t0 = Clock::now();
    c.next_response();
    REQUIRE(c.post("/v1/chat/completions", body));
    const bool done = c.await_body(
        [](const std::string& b) { return b.find("[DONE]") != std::string::npos; },
        llmp::test::latency(30000));
    const long long ms = ms_since(t0);
    REQUIRE(done);
    return ms > 0 ? (200.0 * 1000.0) / static_cast<double>(ms) : 0.0;
  };
  
  const double sse_direct = sse_throughput(direct, chat_body(555, true));
  
  const double sse_proxy = sse_throughput(proxied, chat_body(556, true));
  

  // ---- informational table (v2 headroom record — see M5a report) --------
  const double ovh_p50 = percentile(add_ms, 0.50);
  const double ovh_p99 = percentile(add_ms, 0.99);
  const double ovh_max = percentile(add_ms, 1.00);
  // Build flavor of THIS test binary (the figures below are read for
  // v2-headroom tracking — the label must not lie). clang lacks
  // __SANITIZE_THREAD__; GCC's preprocessor cannot even lex __has_feature
  // inside #if when short-circuited behind && ("missing binary operator
  // before token '(", gcc-13/Ubuntu 24.04), so the feature check must be
  // nested, not guarded (decision #29).
#if defined(__SANITIZE_THREAD__)
  const char* const flavor = "TSan build";
#elif defined(__SANITIZE_ADDRESS__)
  const char* const flavor = "ASan build";
#elif defined(__has_feature)
#  if __has_feature(thread_sanitizer)
  const char* const flavor = "TSan build";
#  elif __has_feature(address_sanitizer)
  const char* const flavor = "ASan build";
#  else
  const char* const flavor = "native build";
#  endif
#else
  const char* const flavor = "native build";
#endif
  std::printf("\n== smoke bench (N=%d non-stream completions, loopback, %s) ==\n",
              kN, flavor);
  std::printf("%-22s %10s %10s %10s\n", "metric (ms)", "p50", "p99", "max");
  std::printf("%-22s %10.2f %10.2f %10.2f\n", "direct", percentile(d_ms, 0.5),
              percentile(d_ms, 0.99), percentile(d_ms, 1.0));
  std::printf("%-22s %10.2f %10.2f %10.2f\n", "through llmp", percentile(p_ms, 0.5),
              percentile(p_ms, 0.99), percentile(p_ms, 1.0));
  std::printf("%-22s %10.2f %10.2f %10.2f\n", "ADDED overhead", ovh_p50, ovh_p99, ovh_max);
  std::printf("SSE passthrough (200 tok @5000 t/s): direct %.1f tok/s | through llmp "
              "%.1f tok/s | ratio %.2f\n",
              sse_direct, sse_proxy, sse_direct > 0.0 ? sse_proxy / sse_direct : 0.0);
  std::fflush(stdout);

  // ---- the ONLY assertion: gross bound (slack-scaled). Non-gating by
  // design — this pins "llmp adds milliseconds, not tens of milliseconds"
  // per request on loopback.
  // Calibrated 2026-11-06: TSan subprocess relay measures p99 6–8 ms on
  // this host (was ≤5 ms on the pre-26.5 toolchain); 15 keeps the bound
  // below the "tens of ms" regression class it exists to catch.
  CHECK_TRUE(ovh_p99 < static_cast<double>(latency(15).count()));

  CHECK_EQ(llmp->terminate(), 0);
  CHECK_EQ(solo.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

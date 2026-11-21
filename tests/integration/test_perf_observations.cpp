// tests/integration — test_perf_observations (modules/perf.md §6, M6a):
// end-to-end observe-only performance pipeline against the real binaries.
//
// Pinned here:
//   * the `done` JSONL record carries the five C7c raw signals — upstream
//     timings (prompt_n/prompt_ms/cache_n) relayed from mockllama's `timings`
//     object and llmp's own k_admit/k_end (≥ 1, self included, slots=1 flow);
//   * `tps` on done is the UPSTREAM-reported predicted_per_second (20), not
//     the wall-clock fallback (C7b precedence, now that mock reports it);
//   * /stats["perf"] populates after traffic: per-backend requests, tps_by_k
//     binned at k=1 (cold gate: samples>0, hot=false), prefill seeded only by
//     actually-prefilled turns, cache_hit seeded by every turn;
//   * warm-cache turn reports prompt_n=0/cache_n>0 (mock LCP affinity) — the
//     plan §3 semantics: prompt_n is what was prefilled THIS turn.
//
// The null-pointer path (no PerfModel ⇒ /stats byte-identical to v0.1.1) is
// pinned in tests/proxy/test_classify_parse (Deps.perf == nullptr there) AND
// end-to-end below: the DEFAULT --tune=off unwires the app tap entirely
// (M6c, decision #35) while the extended done record stays (additive).
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace itest;

std::string body(std::string_view content, bool stream) {
  return std::string("{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\","
                     "\"content\":\"") +
         std::string(content) + "\"}],\"stream\":" + (stream ? "true" : "false") + "}";
}

std::vector<Value> done_records(const std::string& log) {
  std::vector<Value> out;
  size_t pos = 0;
  while (pos < log.size()) {
    const size_t nl = log.find('\n', pos);
    const std::string line = log.substr(pos, nl == std::string::npos
                                                     ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? log.size() : nl + 1;
    if (line.find("\"ev\":\"done\"") == std::string::npos) continue;
    const auto parsed = llmp::json::parse(line);
    if (const auto* v = std::get_if<Value>(&parsed)) out.push_back(std::move(*v));
  }
  return out;
}

}  // namespace

TEST(perf_observations_end_to_end) {
  // speed 20 tok/s: 40-char prompts cost ~2 s cold, 30 tokens ~1.5 s — and
  // every done `tps` must read exactly 20 once the upstream number wins.
  MockProc solo{{"--port", "0", "--slots", "2", "--speed", "20", "--tokens", "30"}};
  REQUIRE_MSG(solo.started(), "mockllama spawn failed");

  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "solo=http://127.0.0.1:" + std::to_string(solo.port()) + ",slots=2,speed=20",
      "--tune", "observe",  // M6c: /stats["perf"] requires a tier (decision #35)
      "--log-json"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE_MSG(llmp->started(), "llmp spawn failed");
  REQUIRE_MSG(llmp->port() != 0, "llmp never reported a port:\n" + llmp->log_contents());
  REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
              "backend never came UP:\n" + llmp->log_contents());

  RawConn r1, r2, r3;
  REQUIRE(r1.connect(llmp->port()) && r2.connect(llmp->port()) &&
          r3.connect(llmp->port()));
  // k-attribution serializer: the proxy's LEASE RELEASE trails the final
  // response byte by microseconds (handler unwind). macOS loopback never
  // re-admits inside that tail; Linux does, and the honest k-admit reading
  // of the next request is then 2 — pushing one sample out of the k=1 bin
  // this test pins. Gate each next request on the router's own active count.
  const auto settle = [&] {
    std::string seen;  // context-on-failure (test_console_output doctrine)
    const auto idle = [&] {
      const Value st = stats(llmp->port());
      seen = llmp::json::dump(st);
      for (const Value& b : st.at("backends").elems())
        if (b.at("name").as_string() == "solo")
          return b.at("active").as_int(-1) == 0;
      return false;  // backend row missing ⇒ keep polling
    };
    REQUIRE_MSG(wait_until(idle, latency(5000)),
                "lease never released; last /stats: " + seen +
                    "\n" + llmp->log_contents());
  };
  // r1: cold buffered turn. r2: SAME prompt buffered → full LCP hit.
  // r3: different prompt, streamed.
  REQUIRE(r1.post("/v1/chat/completions", body("perf probe alpha turn", false)));
  REQUIRE(r1.await_complete(latency(30000)));
  settle();
  REQUIRE(r2.post("/v1/chat/completions", body("perf probe alpha turn", false)));
  REQUIRE(r2.await_complete(latency(30000)));
  settle();
  REQUIRE(r3.post("/v1/chat/completions", body("perf probe beta turn", true)));
  REQUIRE(r3.await_complete(latency(30000)));
  settle();

  // ---- /stats["perf"] while state is warm (before shutdown) ----
  {
    const Value st = stats(llmp->port());
    REQUIRE_MSG(st.has("perf"), "no perf section in /stats:\n" + llmp->log_contents());
    const Value& perf = st.at("perf");
    CHECK(perf.has("config"));
    CHECK(perf.has("backends"));
    REQUIRE(perf.at("backends").has("solo"));
    const Value& b = perf.at("backends").at("solo");
    CHECK_EQ(b.at("requests").as_int(0), int64_t{3});
    CHECK_FALSE(b.at("drift_suspect").as_bool(true));
    REQUIRE(b.at("tps_by_k").is_array());
    REQUIRE_MSG(b.at("tps_by_k").size() == 1, "expected everything in the k=1 bin");
    const Value& bin = b.at("tps_by_k").at(size_t{0});
    CHECK_EQ(bin.at("k").as_int(0), int64_t{1});
    CHECK_EQ(bin.at("samples").as_int(0), int64_t{3});
    CHECK_FALSE(bin.at("hot").as_bool(true));   // 3 < 20-sample gate
    CHECK_EQ(bin.at("tps").as_double(0.0), 20.0);  // upstream nominal t/s
    // prefill seeded ONLY by the two actually-prefilled turns (warm r2 has
    // prompt_n = 0 ⇒ no prefill observation, plan §3):
    CHECK_EQ(b.at("prefill").at("samples").as_int(0), int64_t{2});
    // cache_hit seeded by every turn that touched prompt or cache:
    CHECK_EQ(b.at("cache_hit").at("samples").as_int(0), int64_t{3});
  }

  CHECK_EQ(llmp->terminate(), 0);  // flush the final records

  // ---- done records carry the raw signals ----
  const std::vector<Value> done = done_records(llmp->log_contents());
  REQUIRE_MSG(done.size() == 3, "expected exactly three done records");
  for (const Value& d : done) {
    CHECK_EQ(d.at("backend").as_string(), std::string("solo"));
    CHECK_EQ(d.at("tps").as_double(0.0), 20.0);  // upstream wins (C7b)
    CHECK_TRUE(d.at("k_admit").as_int(0) >= 1);  // self included at admit
    CHECK_TRUE(d.at("k_end").as_int(0) >= 1);    // …and still held at done
    CHECK_TRUE(d.at("prompt_ms").is_number());
  }
  const Value& d1 = done[0];
  CHECK_TRUE(d1.at("prompt_n").as_int(0) >= 20);  // "user\n"+content+"\n" = 27
  CHECK_EQ(d1.at("cache_n").as_int(-1), int64_t{0});
  // mock math: prompt_ms = prompt_n · 1000/speed — pins relay fidelity:
  CHECK(std::fabs(d1.at("prompt_ms").as_double(0.0) -
                  static_cast<double>(d1.at("prompt_n").as_int(0)) * 50.0) < 1.0);
  const Value& d2 = done[1];  // warm turn: prefilled nothing, hit everything
  CHECK_EQ(d2.at("prompt_n").as_int(-1), int64_t{0});
  CHECK_EQ(d2.at("prompt_ms").as_double(-1.0), 0.0);
  CHECK_TRUE(d2.at("cache_n").as_int(0) > 0);
  const Value& d3 = done[2];  // streamed cold turn
  // "perf probe beta turn" shares its prefix with r1/r2 ⇒ the mock's LCP
  // cache serves part of it: prefilled > 0 but LESS than the cold turn.
  CHECK_TRUE(d3.at("prompt_n").as_int(0) > 0);
  CHECK_TRUE(d3.at("prompt_n").as_int(0) < d1.at("prompt_n").as_int(0));
  CHECK_TRUE(d3.at("cache_n").as_int(0) > 0);
  CHECK_EQ(d3.at("tokens").as_int(0), int64_t{31});  // 30 tokens + usage event
  CHECK_EQ(llmp->terminate(), 0);
  CHECK_EQ(solo.terminate(), 0);
}

TEST(tune_off_leaves_no_perf_trace) {
  // Decision #35 doctrine: at the DEFAULT tier the perf pipeline is entirely
  // unwired — /stats has no "perf" section at all (byte-identity surface),
  // while the extended done record (M6a) stays: it is pure log output.
  MockProc solo{{"--port", "0", "--slots", "1", "--speed", "20", "--tokens", "10"}};
  REQUIRE_MSG(solo.started(), "mockllama spawn failed");
  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "solo=http://127.0.0.1:" + std::to_string(solo.port()) + ",slots=1,speed=20",
      "--log-json"};  // no --tune ⇒ off
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE_MSG(llmp->port() != 0, "llmp never reported a port:\n" + llmp->log_contents());
  REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
              "backend never came UP:\n" + llmp->log_contents());

  RawConn r;
  REQUIRE(r.connect(llmp->port()));
  REQUIRE(r.post("/v1/chat/completions", body("off tier probe", false)));
  REQUIRE(r.await_complete(latency(30000)));

  const Value st = stats(llmp->port());
  CHECK_FALSE(st.has("perf"));  // leaked perf section at --tune=off = FAIL
  CHECK(llmp->log_contents().find("perf_drift_suspect") == std::string::npos);

  CHECK_EQ(llmp->terminate(), 0);  // flush the final records
  const std::vector<Value> done = done_records(llmp->log_contents());
  REQUIRE(done.size() == 1);
  CHECK_TRUE(done[0].at("prompt_n").is_number());   // additive fields stay
  CHECK_TRUE(done[0].at("k_admit").is_number());
  CHECK_EQ(done[0].at("tps").as_double(0.0), 20.0);
  CHECK_EQ(solo.terminate(), 0);
}

TEST(perf_drift_alert_is_edge_triggered) {
  // M6c alert wiring (perf.md §3): the mock reports 40 t/s for its first
  // three generations, then 5 (--speed-after, timings-only). With a short
  // --tune-half-life the SLOW estimate follows within a few samples while
  // the 60 s fast witness stays near 40 ⇒ drift_suspect. The tap must emit
  // exactly ONE Warn alert on the rising edge — never per-request spam —
  // and recovery cannot happen inside the test window (fast half-life
  // 60 s), so any later alert line would be a debounce bug.
  MockProc solo{{"--port", "0", "--slots", "1", "--speed", "40", "--tokens", "30",
                 "--speed-after", "3=5"}};
  REQUIRE_MSG(solo.started(), "mockllama spawn failed");
  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "solo=http://127.0.0.1:" + std::to_string(solo.port()) + ",slots=1,speed=40",
      "--tune", "observe", "--tune-min-samples", "3", "--tune-half-life", "0.05",
      "--log-json"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE_MSG(llmp->port() != 0, "llmp never reported a port:\n" + llmp->log_contents());
  REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
              "backend never came UP:\n" + llmp->log_contents());

  bool drift = false;
  int sent = 0;
  while (sent < 100 && !drift) {
    RawConn r;
    REQUIRE(r.connect(llmp->port()));
    REQUIRE(r.post("/v1/chat/completions", body("drift probe " + std::to_string(sent), false)));
    REQUIRE(r.await_complete(latency(30000)));
    ++sent;
    const Value st = stats(llmp->port());
    drift = st.has("perf") && st.at("perf").at("backends").has("solo") &&
            st.at("perf").at("backends").at("solo").at("drift_suspect").as_bool(false);
  }
  REQUIRE_MSG(drift, "drift never reported after " + std::to_string(sent) +
                         " samples (slow half-life 50 ms, values 40→5)");
  // Two more served turns WITH the suspect state held ⇒ no repeat alerts.
  for (int i = 0; i < 2; ++i) {
    RawConn r;
    REQUIRE(r.connect(llmp->port()));
    REQUIRE(r.post("/v1/chat/completions", body("drift probe hold " + std::to_string(i), false)));
    REQUIRE(r.await_complete(latency(30000)));
  }
  CHECK_EQ(llmp->terminate(), 0);  // flush the log

  int warns = 0, infos = 0;
  const std::string log = llmp->log_contents();
  size_t pos = 0;
  while ((pos = log.find("\"perf_drift_suspect\"", pos)) != std::string::npos) {
    const size_t ls = log.rfind('\n', pos);
    const std::string line = log.substr(ls == std::string::npos ? 0 : ls + 1,
                                        log.find('\n', pos) - (ls == std::string::npos ? 0 : ls + 1));
    if (line.find("\"warn\"") != std::string::npos) ++warns;
    if (line.find("\"info\"") != std::string::npos) ++infos;
    ++pos;
  }
  CHECK_EQ_MSG(warns, 1, "rising-edge alert must fire exactly once");
  CHECK_EQ_MSG(infos, 0, "no recovery alert while drift holds");
  CHECK_EQ(solo.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

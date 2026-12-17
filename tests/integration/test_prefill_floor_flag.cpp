// tests/integration — test_prefill_floor_flag (workplan-41 §5, decision #41):
// the mockllama flags that make the prefill floor expressible at all. Pins
// ONLY the flag's plumbing — not any routing claim, which the later
// `test_tune_*` flip leg owns (workplan-41 §6).
//
// The defect the flags exist to reproduce: a real box's reported prompt_ms is
// `uncached/rate + floor` (cache lookup, batch admission, first token — ~330 ms
// measured on a live box), so `prompt_n ÷ prompt_ms` is a mix of a floor and a
// rate, and the estimator that reads it converges on the workload's prompt
// LENGTH instead of the box's prefill speed. Today's mock reported exactly
// `uncached·1000/speed`: no floor, so the arithmetic was unprovable.
//
// Pinned here, against mockllama directly for the first two cases (these are
// tooling contracts, not proxy claims — the doctrine of test_mockllama_pow):
//   * `--prefill-floor 300` inflates the reported prompt_ms (under BOTH key
//     names, `timings` and `timing_ms`) by EXACTLY 300 ms for the same request
//     shape on an otherwise identical box booted without the flag;
//   * it moves nothing else: prompt_n, cache_n, predicted_ms and
//     predicted_per_second are identical between the two boxes — reporting
//     only, exactly as --speed-after and --load-curve promise;
//   * a turn that re-evaluated nothing (the mock's LCP serves the whole prompt)
//     still reports prompt_n = 0 / prompt_ms = 0 WITH the floor armed. The
//     floor is per-turn and only on prefills: charging it on a full hit would
//     invent work the box did not do, and half of #41's bias IS that asymmetry;
//   * `--prefill-floor-after N=MS` follows the --speed-after precedent: the
//     first N generations report today's prompt_ms, N+1.. report MS of floor —
//     measured as the DELTA to each generation's own prompt_n·1000/speed, so
//     the pin does not depend on the mock's slot LCP;
//   * the floor survives the proxy: the `done` JSONL record (what the step-0
//     fit in workplan-41 §2 actually reads, via scripts/tune-check.py) carries
//     the inflated prompt_ms verbatim, with prompt_n and cache_n unchanged.
//
// Budgets are latency()-scaled per 00-infra §4; the suite is RUN_SERIAL (see
// CMakeLists.txt): its exact-equality timing asserts measure the mock's own
// arithmetic, and a sibling suite's boot storm on a 2-core runner is not
// something a bound should absorb — isolate the measurement, do not widen it.
// Ports are kernel-assigned (--port 0) like every other integration fleet.
#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include <llmp/json/json.hpp>

#include "proc_env.hpp"

namespace {

using itest::LmpProc;
using itest::MockProc;
using itest::RawConn;
using llmp::json::Value;
using llmp::test::latency;

// Tolerance CHECK with the kit's report line (the kit ships only exact
// CHECK_EQ — these are computed floats, and prompt_ms travels through a JSON
// double, so an exact compare would pin the encoder rather than the flag).
inline void check_near(double got, double want, double eps, const char* what,
                       const char* file, int line) {
  if (!(std::fabs(got - want) < eps))
    ::llmp::test::report(file, line,
                         std::string("CHECK_NEAR(") + what + ") -> " +
                             std::to_string(got) + " vs " + std::to_string(want));
}
#define CHECK_NEAR(got, want, eps, what) \
  check_near((got), (want), (eps), (what), __FILE__, __LINE__)

// POST /v1/chat/completions (buffered) → parsed answer, read on a fresh
// connection so no response framing can bleed into the next read.
Value post_chat(uint16_t port, std::string_view content) {
  RawConn c;
  REQUIRE(c.connect(port));
  REQUIRE(c.post("/v1/chat/completions", mtest::chat_body(content, false)));
  REQUIRE(c.await_complete(latency(15000)));
  REQUIRE_MSG(c.status() == 200, "completion did not answer 200");
  const auto parsed = llmp::json::parse(c.body());
  const auto* v = std::get_if<Value>(&parsed);
  REQUIRE_MSG(v != nullptr && v->is_object(), "completion answer is not JSON");
  return *v;
}

// The reported prompt term under the REAL llama.cpp key name.
double reported_prompt_ms(const Value& r) {
  return r.at("timings").at("prompt_ms").as_double(-1.0);
}
int64_t reported_prompt_n(const Value& r) {
  return r.at("timings").at("prompt_n").as_int(-1);
}

// speed 100 ⇒ every unfloored prompt costs exactly prompt_n · 10 ms, an exact
// double: the flag's delta is then readable as an exact subtraction rather
// than a band.
constexpr double kSpeed = 100.0;
double unfloored_ms(const Value& r) {
  return static_cast<double>(reported_prompt_n(r)) * 1000.0 / kSpeed;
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

TEST(prefill_floor_inflates_prompt_ms_and_nothing_else) {
  // Two boxes, same spec, same request shape; ONE flag apart. Every field
  // except the prompt timing must come back IDENTICAL — that identity is the
  // "timings reporting only" promise, and it is what makes a later lane's
  // placement flip attributable to the floor rather than to a side effect.
  MockProc floored{{"--port", "0", "--slots", "1", "--speed", "100",
                    "--tokens", "4", "--prefill-floor", "300"}};
  MockProc plain{{"--port", "0", "--slots", "1", "--speed", "100", "--tokens", "4"}};
  REQUIRE_MSG(floored.started() && floored.port() != 0, "floored mock spawn failed");
  REQUIRE_MSG(plain.started() && plain.port() != 0, "baseline mock spawn failed");

  const std::string prompt = "floor probe cold turn";
  const Value off = post_chat(plain.port(), prompt);
  const Value on = post_chat(floored.port(), prompt);

  // Same shape ⇒ same reported prompt_n/cache_n on both, and the baseline is
  // still today's exact golden math (the pre-#41 goldens stand at floor 0).
  REQUIRE(reported_prompt_n(off) > 0);
  CHECK_EQ(reported_prompt_n(on), reported_prompt_n(off));
  CHECK_EQ(off.at("timings").at("cache_n").as_int(-1), int64_t{0});
  CHECK_EQ(on.at("timings").at("cache_n").as_int(-1), int64_t{0});
  CHECK_NEAR(reported_prompt_ms(off), unfloored_ms(off), 0.01,
             "floor 0 must stay exactly uncached·1000/speed");
  CHECK_NEAR(reported_prompt_ms(on), unfloored_ms(on) + 300.0, 0.01,
             "--prefill-floor 300 adds 300 ms to prompt_ms");
  CHECK_NEAR(reported_prompt_ms(on) - reported_prompt_ms(off), 300.0, 0.01,
             "same shape, one flag: the delta IS the floor");
  // Both key names carry the same object, so a reader on either sees the floor.
  CHECK_NEAR(off.at("timing_ms").at("prompt_ms").as_double(-1.0),
             reported_prompt_ms(off), 0.01, "legacy timing_ms key matches");
  CHECK_NEAR(on.at("timing_ms").at("prompt_ms").as_double(-1.0),
             reported_prompt_ms(on), 0.01, "legacy timing_ms key carries floor");
  // …and nothing else moved: the decode window and the reuse counters are
  // exactly what --speed and the slot LCP already produced.
  CHECK_NEAR(on.at("timings").at("predicted_ms").as_double(0.0), 40.0, 0.01,
             "predicted_ms must be untouched by the floor");
  CHECK_NEAR(off.at("timings").at("predicted_ms").as_double(0.0),
             on.at("timings").at("predicted_ms").as_double(-1.0), 0.01,
             "predicted_ms identical across the two boxes");
  CHECK_NEAR(on.at("timings").at("predicted_per_second").as_double(0.0), kSpeed,
             0.01, "reported rate must be untouched by the floor");
  CHECK_EQ(off.at("usage").at("prompt_tokens").as_int(-1),
           on.at("usage").at("prompt_tokens").as_int(0));

  // Same prompt again on the FLOORED box: the LCP serves all of it, so the turn
  // prefills nothing and reports the floor NOT at all. A floor charged here
  // would fake a prefill the box never ran (workplan-41 §1's full-hit half of
  // the bias is a llmp pricing question, not a license for the mock to lie).
  const Value hit = post_chat(floored.port(), prompt);
  CHECK_EQ(reported_prompt_n(hit), int64_t{0});
  CHECK_NEAR(reported_prompt_ms(hit), 0.0, 0.01,
             "a full cache hit reports prompt_ms 0 with the floor armed");
  CHECK_TRUE(hit.at("timings").at("cache_n").as_int(0) > 0);

  CHECK_EQ(plain.terminate(), 0);
  CHECK_EQ(floored.terminate(), 0);
}

TEST(prefill_floor_after_switches_at_generation_n) {
  // The --speed-after precedent on the floor axis: generations 1..2 report
  // today's prompt_ms, generation 3 reports 300 ms of floor. Distinct prompts
  // with distinct first characters, so no slot's LCP can serve a later turn;
  // the assertion is each generation's OWN delta over its own prompt_n term,
  // which pins the switch without depending on how much the mock reused.
  MockProc m{{"--port", "0", "--slots", "2", "--speed", "100", "--tokens", "4",
              "--prefill-floor-after", "2=300"}};
  REQUIRE_MSG(m.started() && m.port() != 0, "mockllama spawn failed");

  const Value g1 = post_chat(m.port(), "aaa floor probe one");
  const Value g2 = post_chat(m.port(), "bbb floor probe two");
  const Value g3 = post_chat(m.port(), "ccc floor probe three");

  // Generations 1 and 2: no floor. Both are written out rather than looped, so
  // a failure names the generation that missed.
  CHECK_NEAR(reported_prompt_ms(g1) - unfloored_ms(g1), 0.0, 0.01,
             "generation 1 must report today's prompt_ms");
  CHECK_NEAR(reported_prompt_ms(g2) - unfloored_ms(g2), 0.0, 0.01,
             "generation N must report today's prompt_ms");
  CHECK_NEAR(reported_prompt_ms(g3) - unfloored_ms(g3), 300.0, 0.01,
             "generation N+1 must report the switched floor");
  // The switch is a REPORTED-floor change only: the decode window never moved.
  CHECK_NEAR(g3.at("timings").at("predicted_ms").as_double(0.0),
             g1.at("timings").at("predicted_ms").as_double(-1.0), 0.01,
             "the floor switch must not touch the decode window");
  CHECK_EQ(m.terminate(), 0);
}

TEST(floor_survives_the_proxy_into_the_done_record) {
  // The record the #41 fit reads: llmp relays prompt_ms verbatim (its own parse
  // keeps any finite value ≥ 0), so the floor must arrive whole while
  // prompt_n/cache_n stay the mock's — otherwise a step-0 fit run against
  // llmp's JSONL would be fitting a re-derived number, not the box's.
  MockProc m{{"--port", "0", "--slots", "1", "--speed", "100", "--tokens", "6",
              "--prefill-floor", "330"}};
  REQUIRE_MSG(m.started() && m.port() != 0, "mockllama spawn failed");
  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "floor=http://127.0.0.1:" + std::to_string(m.port()) + ",slots=1,speed=100",
      "--tune", "observe",  // the tier that reads these signals (decision #35)
      "--log-json"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE_MSG(llmp->started(), "llmp spawn failed");
  REQUIRE_MSG(llmp->port() != 0, "llmp never reported a port:\n" + llmp->log_contents());
  REQUIRE_MSG(itest::wait_backends_healthy(llmp->port(), latency(15000)),
              "backend never came UP:\n" + llmp->log_contents());

  RawConn r;
  REQUIRE(r.connect(llmp->port()));
  REQUIRE(r.post("/v1/chat/completions", mtest::chat_body("floored turn through the proxy", false)));
  REQUIRE(r.await_complete(latency(30000)));
  CHECK_EQ(llmp->terminate(), 0);  // flush the final records

  const std::vector<Value> done = done_records(llmp->log_contents());
  REQUIRE_MSG(done.size() == 1, "expected exactly one done record");
  const Value& d = done[0];
  CHECK_EQ(d.at("backend").as_string(), std::string("floor"));
  REQUIRE_MSG(d.at("prompt_n").as_int(0) > 0,
              "the turn must report a prefill:\n" + llmp->log_contents());
  CHECK_EQ(d.at("cache_n").as_int(-1), int64_t{0});
  CHECK_NEAR(d.at("prompt_ms").as_double(-1.0),
             static_cast<double>(d.at("prompt_n").as_int(0)) * 1000.0 / kSpeed + 330.0,
             0.01, "the done record must carry prompt_ms + floor verbatim");
  CHECK_EQ(m.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

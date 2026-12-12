// tests/integration — test_audit_measured (M7.1 tuning audit, llmp-spec §5.3
// `perf.tuning`, decision #40) on the real binaries. Three claims:
//
//   A  THE DECISION EXPLAINS ITSELF: at --tune=measured every placement
//      stamps WHY its box won onto the `start` record (via/price/runner and
//      the two naive baselines priced by the same score), the fleet ledger
//      counts the disagreement and quotes the alternative, and the box that
//      MEASURED fast wins while the box the operator's WORDS praised is
//      named as the alternative it beat. Same fleet at --tune=cache: not one
//      audit key anywhere (the tier freeze, asserted by substring absence on
//      the JSONL stream AND by key absence in /stats), and placement stays
//      loyal to the higher hint.
//   B  THE TUNER'S OWN ACTIONS ARE FACTS ON THE BUS: an idle probe appears
//      as a `probe` record with the answer it got, and the moment the
//      belief crosses the trust gate the ticker says so (`trust`), with the
//      provenance ledger crediting the PROBE (not traffic) as the witness.
//   C  A MOVE IS WRITTEN DOWN: the migration seam's veto emits `migrate`
//      with the ratio that fired it, and the fleet ledger counts it.
//
// Choreography: unique prompts defeat affinity except where a session is
// deliberately pinned (test_tune_measured doctrine); probes carry the
// beliefs so nothing here races a warm-up phase. Ports kernel-assigned;
// nothing here goes near the live proxy.
#include <chrono>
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

// perf.backends.<be> (Null when absent).
Value perf_of(uint16_t port, const std::string& be) {
  const Value st = stats(port);
  if (!st.has("perf")) return Value();
  const Value& bs = st.at("perf").at("backends");
  if (!bs.has(be)) return Value();
  return bs.at(be);
}

Value tuning_of(uint16_t port) {
  const Value st = stats(port);
  if (!st.has("perf") || !st.at("perf").has("tuning")) return Value();
  return st.at("perf").at("tuning");
}

int total_active(uint16_t port) {
  const Value st = stats(port);
  int n = 0;
  for (const Value& b : st.at("backends").elems())
    n += static_cast<int>(b.at("active").as_int(0));
  return n;
}

// One non-stream request to completion; returns the X-LLMP-Backend decision.
std::string chat(uint16_t port, const std::string& prompt) {
  RawConn c;
  REQUIRE_MSG(c.connect(port), "client connect failed");
  const int base = total_active(port);
  REQUIRE(c.post("/v1/chat/completions", mtest::chat_body(prompt, false)));
  REQUIRE_MSG(c.await_complete(latency(30000)), "chat did not complete");
  REQUIRE_MSG(c.status() == 200, "chat not 200");
  const std::string backend = c.header("X-LLMP-Backend");
  REQUIRE_MSG(wait_until([&] { return total_active(port) <= base; }, latency(10000)),
              "gauge never returned to pre-chat value");
  return backend;
}

// ---- the JSONL stream is the audit record: read it back from the log -----
std::vector<Value> records_named(const std::string& log, const std::string& ev) {
  std::vector<Value> out;
  const std::string needle = "\"ev\":\"" + ev + "\"";
  size_t pos = 0;
  while (pos < log.size()) {
    const size_t nl = log.find('\n', pos);
    const std::string line =
        log.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? log.size() : nl + 1;
    if (line.find(needle) == std::string::npos) continue;
    const auto parsed = llmp::json::parse(line);
    if (const auto* v = std::get_if<Value>(&parsed)) out.push_back(std::move(*v));
  }
  return out;
}

// ---- fleet ----------------------------------------------------------------
MockProc make_mock(const std::vector<std::string>& extra) {
  std::vector<std::string> a{"--port", "0", "--slots", "2"};
  for (const auto& e : extra) a.push_back(e);
  return MockProc{std::move(a)};
}

struct Fleet {
  Fleet(std::vector<std::string> aextra, std::vector<std::string> bextra,
        long ahint, long bhint)
      : alpha(make_mock(aextra)), beta(make_mock(bextra)) {
    REQUIRE_MSG(alpha.started() && beta.started(), "mockllama spawn failed");
    args = {"--port", "0", "--cache-reserve", "0",
            "--backend",
            "alpha=http://127.0.0.1:" + num(alpha.port()) + ",slots=2,speed=" +
                num(ahint),
            "--backend",
            "beta=http://127.0.0.1:" + num(beta.port()) + ",slots=2,speed=" +
                num(bhint)};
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

// ---- A ---------------------------------------------------------------------

TEST(measured_placements_stamp_why_and_the_quote_prices_the_road_not_taken) {
  // alpha TRUTH 100, hint 10. beta TRUTH 10, hint 100. The operator's words
  // and the measurements disagree on purpose: the audit has to show BOTH the
  // decision and what the naive policy would have paid.
  Fleet f{{"--speed", "100", "--tokens", "32"},
          {"--speed", "10", "--tokens", "32"},
          10, 100};
  const std::unique_ptr<LmpProc> l =
      f.boot({"--tune", "measured", "--log-json", "--probe-interval", "5",
              "--probe-tokens", "32", "--tick-interval", "0.5"});
  const uint16_t p = l->port();

  // Probes alone believe both boxes on the first idle ticks (no warm-up
  // traffic, no wall-clock race): wait for the ledger to say 2 reliable.
  REQUIRE_MSG(wait_until([&] {
                const Value t = tuning_of(p);
                return !t.is_null() && t.at("trust").at("trusted").as_int(0) >= 2;
              },
              latency(20000)),
              "probes never believed both boxes: " + llmp::json::dump(tuning_of(p)));

  for (int i = 1; i <= 6; ++i)
    CHECK_EQ_MSG(chat(p, "audit turn " + num(i)), std::string("alpha"),
                 "the measured box lost to the loud hint (turn " + num(i) + ")");

  // /stats: the fleet ledger exists, counts the placements, disagrees with
  // the hint baseline, and quotes the alternative.
  const Value t = tuning_of(p);
  REQUIRE(!t.is_null());
  CHECK(t.at("placements").at("total").as_int(0) >= 6);
  CHECK(t.at("placements").at("belief").as_int(0) >= 1);
  CHECK(t.at("disagreement").at("hint").as_int(0) >= 6);  // the hint wanted beta
  CHECK_EQ(t.at("migrations").as_int(-1), int64_t{0});
  REQUIRE(t.has("quote"));
  CHECK(t.at("quote").at("tokens").as_int(0) >= 6 * 32);
  const Value& q = t.at("quote").at("tok_s");
  CHECK(q.at("tuned").as_double(0) > 40.0);   // alpha, measured toward 100
  CHECK(q.at("hint").at("tok_s").as_double(999) < 45.0);  // beta, measured toward 10
  CHECK(q.at("hint").at("tokens").as_int(0) > 0);
  REQUIRE(t.has("calibration"));
  CHECK(t.at("calibration").at("n").as_int(0) >= 2);  // both boxes were fused

  // Per-backend: the belief in operator words + the provenance split.
  const Value a = perf_of(p, "alpha");
  REQUIRE(a.has("measured"));
  CHECK(a.at("measured").at("confidence").as_string() == std::string("reliable"));
  CHECK(a.at("measured").at("band_lo_tps").as_double(0) > 0.0);
  CHECK(a.at("measured").at("band_hi_tps").as_double(0) >=
        a.at("measured").at("band_lo_tps").as_double(0));
  REQUIRE(a.has("audit"));
  CHECK(a.at("audit").at("samples").at("probe").as_int(0) >= 1);
  CHECK(a.at("audit").at("samples").at("client").as_int(0) >= 1);
  CHECK(a.at("audit").at("lengths_used").size() == 6u);

  // The stream: every start carries the stamp, and it says the truth about
  // the alternative the tuner beat.
  const std::string log = l->log_contents();
  const std::vector<Value> starts = records_named(log, "start");
  REQUIRE_MSG(starts.size() >= 6,
              "start records missing: " + num(static_cast<long long>(starts.size())));
  int stamped = 0;
  for (const Value& s : starts) {
    if (!s.has("tune")) continue;
    ++stamped;
    const Value& tu = s.at("tune");
    const std::string via = std::string(tu.at("via").as_string());
    CHECK(via == "hot" || via == "belief" || via == "prior");
    CHECK(tu.at("price").as_double(0) > 0.0);
    if (tu.at("div_hint").as_bool(false)) {
      // A divergence claim must come with the price of the box it replaced.
      CHECK_EQ(tu.at("runner").as_string(), std::string("beta"));
      CHECK(tu.at("alt_hint").as_double(0) > 0.0);
      CHECK(tu.at("alt_hint").as_double(0) < tu.at("price").as_double(1e9));
    }
  }
  CHECK_EQ_MSG(stamped, static_cast<int>(starts.size()),
               "a measured placement went unstamped");
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

TEST(cache_tier_grows_no_audit_key_anywhere) {
  // THE FREEZE: identical fleet, identical traffic, one flag down. No tune
  // object on any start, no tuner-action records, no `tuning` ledger, no
  // `audit`/band keys — and placement obeys the hint (beta), the v0.5.0 way.
  Fleet f{{"--speed", "100", "--tokens", "32"},
          {"--speed", "10", "--tokens", "32"},
          10, 100};
  const std::unique_ptr<LmpProc> l =
      f.boot({"--tune", "cache", "--log-json", "--probe-interval", "5",
              "--probe-tokens", "32", "--tick-interval", "0.5"});
  const uint16_t p = l->port();

  for (int i = 1; i <= 4; ++i)
    CHECK_EQ_MSG(chat(p, "cache turn " + num(i)), std::string("beta"),
                 "the cache tier grew an opinion it must not have (turn " + num(i) + ")");
  std::this_thread::sleep_for(latency(7000));  // two probe windows would have fired

  const std::string log = l->log_contents();
  for (const char* needle : {"\"tune\"", "\"ev\":\"probe\"", "\"ev\":\"trust\"",
                             "\"ev\":\"migrate\"", "\"ev\":\"fit\""})
    CHECK_EQ(log.find(needle), std::string::npos);  // a lower tier never speaks

  const Value st = stats(p);
  CHECK_TRUE(tuning_of(p).is_null());
  if (st.has("perf")) {
    const Value& bs = st.at("perf").at("backends");
    for (const auto& kv : bs.items()) {
      CHECK(!kv.second.has("audit"));
      CHECK(!kv.second.has("measured"));
    }
  }
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

// ---- B ---------------------------------------------------------------------

TEST(probe_and_trust_are_facts_on_the_bus) {
  // A box NO traffic ever touches becomes believed by being ASKED, and both
  // the asking and the believing are written down.
  Fleet f{{"--speed", "80", "--tokens", "32"},
          {"--speed", "80", "--tokens", "32"},
          20, 20};
  const std::unique_ptr<LmpProc> l =
      f.boot({"--tune", "measured", "--log-json", "--probe-interval", "5",
              "--probe-tokens", "32", "--tick-interval", "0.5"});
  const uint16_t p = l->port();

  std::vector<Value> probes, trusts;
  REQUIRE_MSG(wait_until(
                  [&] {
                    probes = records_named(l->log_contents(), "probe");
                    trusts = records_named(l->log_contents(), "trust");
                    return probes.size() >= 2 && !trusts.empty();
                  },
                  latency(20000)),
              "no probe/trust records in the stream: probes=" +
                  num(static_cast<long long>(probes.size())) +
                  " trusts=" + num(static_cast<long long>(trusts.size())));

  bool adopted = false;
  for (const Value& pr : probes) {
    if (!pr.at("ok").as_bool(false)) continue;
    adopted = true;
    CHECK(pr.at("tps").as_double(0) > 1.0);
    CHECK(pr.at("tokens").as_int(0) >= 1);
    CHECK(pr.at("ms").as_int(-1) >= 0);
    CHECK(!pr.has("err"));
  }
  CHECK_EQ_MSG(adopted, true, "every probe record in the stream was a failure");
  for (const Value& tr : trusts) {
    CHECK_TRUE(tr.at("trusted").as_bool(false));
    CHECK(tr.at("n_eff").as_double(0) >= 5.0);  // the gate that opened
    CHECK(tr.at("backend").as_string() == std::string("alpha") ||
          tr.at("backend").as_string() == std::string("beta"));
  }

  // The provenance ledger says WHO told the tuner: a probe, not traffic —
  // and the box was never given real work, so `client` stays 0 for it.
  const Value a = perf_of(p, "alpha");
  REQUIRE(a.has("audit"));
  CHECK(a.at("audit").at("samples").at("probe").as_int(0) >= 1);
  // The traffic ledger is the CLIENT's: a box believed purely by asking has
  // zero live witnesses, and the audit says so instead of letting the probe
  // count twice (the bin it fed is fed by the probe, not by a request).
  CHECK_EQ(a.at("audit").at("samples").at("client").as_int(-1), int64_t{0});
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

// ---- C ---------------------------------------------------------------------

TEST(a_migration_is_written_down_with_its_ratio) {
  // D's world (test_tune_measured): P binds to the box the hint praises
  // (beta, truth 40); the leftovers believe alpha (truth 100); the sustained
  // 2.5x margin moves P, and the move lands on the bus.
  Fleet f{{"--speed", "100", "--tokens", "24"},
          {"--speed", "40", "--tokens", "24"},
          70, 100};
  const std::unique_ptr<LmpProc> l =
      f.boot({"--tune", "measured", "--log-json", "--probe-interval", "inf",
              "--migrate-margin", "1.25", "--migrate-dwell", "1",
              "--migrate-cooldown", "0", "--tick-interval", "0.5"});
  const uint16_t p = l->port();

  CHECK_EQ(chat(p, "session P bound"), std::string("beta"));
  for (int i = 1; i <= 28; ++i) chat(p, "teach t" + num(i));
  std::string last = "beta";
  bool moved = false;
  for (int i = 0; i < 12 && !moved; ++i) {
    last = chat(p, "session P bound");
    if (last != "beta") moved = true;
    else std::this_thread::sleep_for(latency(600));
  }
  if (!moved)
    std::cout << "[ WHY ] bound session never relocated (last " << last
              << ") — the migrate record cannot be asserted\n";
  CHECK(moved);
  if (moved) {
    CHECK_EQ(last, std::string("alpha"));
    const std::vector<Value> mig = records_named(l->log_contents(), "migrate");
    REQUIRE_MSG(!mig.empty(), "the move left no record");
    CHECK_EQ(mig.back().at("from").as_string(), std::string("beta"));
    CHECK_EQ(mig.back().at("to").as_string(), std::string("alpha"));
    CHECK(mig.back().at("ratio").as_double(0) >= 1.25);
    CHECK(tuning_of(p).at("migrations").as_int(0) >= 1);
  }
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

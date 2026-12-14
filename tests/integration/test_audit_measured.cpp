// tests/integration — test_audit_measured (M7.1 tuning audit, llmp-spec §5.3
// `perf.tuning`, decision #40; the probe's route ladder, #39's v0.5.2
// amendment) on the real binaries. Four claims:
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
//   D  THE PROBE ASKS WHERE THE BOX ANSWERS (v0.5.2): a backend with no
//      completion surface is still measured — the route ladder finds the chat
//      surface and asks in its dialect — and a backend with no generation
//      surface at all writes ONE verdict on the bus and is never asked again
//      (both shapes are the live fleet's; v0.5.1 logged `probe FAILED (HTTP
//      404)` at every interval because it assumed llama.cpp's legacy route).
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

// testkit has no CHECK_MSG — plain CHECK has no message channel, and a probe
// count or a latched-backend count is unreadable without the number.
#define CHECK_MSG(expr, msg) CHECK_EQ_MSG(static_cast<bool>(expr), true, msg)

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
  // And the SAME prompt twice more: at the top tier these are priced keeps, so
  // the freeze has to reach them too — a cache-tier fleet's log must not grow a
  // `keep` record just because a binding held.
  for (int i = 0; i < 2; ++i) CHECK_EQ(chat(p, "cache turn 1"), std::string("beta"));
  std::this_thread::sleep_for(latency(7000));  // two probe windows would have fired

  const std::string log = l->log_contents();
  for (const char* needle : {"\"tune\"", "\"ev\":\"probe\"", "\"ev\":\"trust\"",
                             "\"ev\":\"migrate\"", "\"ev\":\"fit\"",
                             "\"keep\":true"})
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

// ---- D ---------------------------------------------------------------------
//
// The probe asks the box where the box GENERATES (v0.5.2). v0.5.1 hardcoded
// llama.cpp's legacy /completion, and the fleet that shipped on its first day
// answers that route with 404 — every idle tick, forever:
//
//   [00:54:02] probe   jaguar FAILED (HTTP 404)
//
// Two halves, both from the live fleet: a build with only the chat surface is
// still measured, and a build with no surface at all says so ONCE and is then
// left alone.
TEST(the_probe_asks_where_the_backend_answers) {
  Fleet f{{"--speed", "80", "--tokens", "32", "--no-completion-endpoint",
           "--no-v1-completions-endpoint"},
          {"--speed", "80", "--tokens", "32"},
          20, 20};
  const std::unique_ptr<LmpProc> l =
      f.boot({"--tune", "measured", "--log-json", "--probe-interval", "5",
              "--probe-tokens", "32", "--tick-interval", "0.5"});
  const uint16_t p = l->port();

  // alpha has NO completion route: the only way its belief forms is a probe
  // that discovered /v1/chat/completions and asked in that dialect.
  std::vector<Value> probes;
  REQUIRE_MSG(wait_until(
                  [&] {
                    probes = records_named(l->log_contents(), "probe");
                    for (const Value& pr : probes)
                      if (pr.at("backend").as_string() == std::string("alpha") &&
                          pr.at("ok").as_bool(false))
                        return true;
                    return false;
                  },
                  latency(20000)),
              "the chat-only backend was never probed successfully: " +
                  l->log_contents());

  // Not one 404 on the bus. This is the whole regression in one absence: the
  // route was missing, not the backend, and an audit that reports the wrong
  // noun is worse than the silence it replaced.
  for (const Value& pr : probes)
    CHECK(pr.at("err").as_string().find("404") == std::string::npos);

  // The belief's witness is the probe, and the box's own ledger counts the ask
  // — a synthetic decode on the machine is a fact the machine should admit.
  const Value a = perf_of(p, "alpha");
  REQUIRE_MSG(a.has("audit"), "alpha grew no audit: " + llmp::json::dump(a));
  CHECK(a.at("audit").at("samples").at("probe").as_int(0) >= 1);
  // The document lives in a named local: elems() borrows from it, so iterating
  // straight off stats(p).at(...) would walk a vector whose owner is gone.
  const Value st = stats(p);
  bool probed_in_stats = false;
  for (const Value& b : st.at("backends").elems()) {
    if (b.at("name").as_string() != std::string("alpha")) continue;
    REQUIRE_MSG(b.has("probing"), "alpha's probe ledger absent");
    probed_in_stats = true;
    CHECK(b.at("probing").at("requests").as_int(0) >= 1);
    CHECK(b.at("probing").at("ok").as_int(0) >= 1);
    CHECK(b.at("probing").at("tokens").as_int(0) >= 1);
  }
  CHECK(probed_in_stats);
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

TEST(a_box_with_no_probeable_route_says_so_once) {
  // alpha answers /health, /props, /slots, /metrics and NOTHING that generates.
  Fleet f{{"--speed", "80", "--tokens", "32", "--no-completion-endpoint",
           "--no-v1-completions-endpoint", "--no-chat-endpoint"},
          {"--speed", "80", "--tokens", "32"},
          20, 20};
  const std::unique_ptr<LmpProc> l =
      f.boot({"--tune", "measured", "--log-json", "--probe-interval", "5",
              "--probe-tokens", "32", "--tick-interval", "0.5"});
  const uint16_t p = l->port();

  auto alpha_probes = [&] {
    std::vector<Value> out;
    for (const Value& pr : records_named(l->log_contents(), "probe"))
      if (pr.at("backend").as_string() == std::string("alpha")) out.push_back(pr);
    return out;
  };
  std::vector<Value> mine;
  REQUIRE_MSG(wait_until([&] {
                mine = alpha_probes();
                return !mine.empty();
              },
              latency(20000)),
              "the probeable-route verdict never reached the bus: " +
                  l->log_contents());
  CHECK_EQ(mine.back().at("ok").as_bool(true), false);
  const std::string err(mine.back().at("err").as_string());
  CHECK_CONTAINS(err, "no probeable route");
  CHECK_CONTAINS(err, "/completion");
  CHECK_CONTAINS(err, "/v1/completions");
  CHECK_CONTAINS(err, "/v1/chat/completions");

  // Then SILENCE for that box. Two and a half probe intervals: without the
  // latch alpha would add two more records here — four backends at 5 s is a
  // line a second per box, which is not an audit trail, it is noise that buries
  // the traffic it describes.
  std::this_thread::sleep_for(latency(13000));
  mine = alpha_probes();
  CHECK_EQ_MSG(mine.size(), size_t{1},
               "a latched backend kept being asked: " + l->log_contents());
  // And the silence is the LATCH, not a dead ticker. beta is asked on the SAME
  // scheduler, and its belief then crosses the gate — a record the ticker
  // produces every tick by draining the model's edges. Note the assertion is
  // that, not "beta kept probing forever": a neighbour whose belief became
  // trustworthy SHOULD stop being probed, and pinning ≥2 asks would be pinning
  // a belief that never opened.
  size_t beta_probes = 0;
  for (const Value& pr : records_named(l->log_contents(), "probe"))
    if (pr.at("backend").as_string() == std::string("beta") &&
        pr.at("ok").as_bool(false))
      ++beta_probes;
  CHECK_MSG(beta_probes >= 1,
            "the neighbour was never probed either (probes=" +
                num(static_cast<long long>(beta_probes)) + ")");
  CHECK_MSG(wait_until(
                [&] {
                  for (const Value& tr :
                       records_named(l->log_contents(), "trust"))
                    if (tr.at("backend").as_string() == std::string("beta") &&
                        tr.at("trusted").as_bool(false))
                      return true;
                  return false;
                },
                latency(15000)),
            "the ticker died with the latch: beta never reached the trust gate");

  // The ledger tells the truth about the silence: ONE ask ever, none of them
  // adopted, and no belief formed — so placement prices that box from its prior
  // alone, which is what "nothing answered" means in its arithmetic. (The
  // `probing` ledger counts asks, and an ask that never reached the wire is not
  // one: 2 probes here would mean the latch let a second call out.)
  bool ledger_seen = false;
  const Value st = stats(p);
  for (const Value& b : st.at("backends").elems()) {
    if (b.at("name").as_string() != std::string("alpha")) continue;
    REQUIRE_MSG(b.has("probing"), "alpha's probe ledger absent");
    ledger_seen = true;
    CHECK_EQ(b.at("probing").at("requests").as_int(0), int64_t{1});
    CHECK_EQ(b.at("probing").at("ok").as_int(-1), int64_t{0});
  }
  CHECK(ledger_seen);
  CHECK_FALSE(perf_of(p, "alpha").has("measured"));
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

// ---- E ---------------------------------------------------------------------
//
// A PRICED KEEP. A session whose binding held contested nothing, but it was
// BILLED: the box's current score priced the admit. That admit used to write no
// record at all, so a prefix-bound workload — the ordinary shape of a caching
// client, and the majority of its requests — left the audit while paying for it.
TEST(a_kept_binding_is_priced_and_says_it_was_kept) {
  Fleet f{{"--speed", "50", "--tokens", "24"},
          {"--speed", "50", "--tokens", "24"},
          50, 50};
  const std::unique_ptr<LmpProc> l =
      f.boot({"--tune", "measured", "--log-json", "--probe-interval", "inf",
              "--tick-interval", "0.5"});
  const uint16_t p = l->port();

  // One conversation asked the same thing four times: the first admit chooses a
  // box, the binding it made keeps the rest.
  const std::string first = chat(p, "the same conversation every time");
  for (int i = 0; i < 3; ++i)
    CHECK_EQ_MSG(chat(p, "the same conversation every time"), first,
                 "a held binding moved the session (round " + num(i) + ")");

  int chosen = 0, kept = 0;
  for (const Value& s : records_named(l->log_contents(), "start")) {
    if (!s.has("tune")) continue;
    const Value& tu = s.at("tune");
    CHECK_MSG(tu.at("price").as_double(0) > 0.0,
              "a priced row that prices nothing");
    if (!tu.has("keep")) {
      ++chosen;
      continue;
    }
    ++kept;
    CHECK(tu.at("keep").as_bool(false));
    // A keep contested NOTHING, so it has no rival and no baseline to report;
    // a keep that claimed a divergence would be inventing a road not taken.
    CHECK_MSG(!tu.has("runner"), "a kept binding named a rival it never compared");
    CHECK_MSG(!tu.has("ratio"), "a kept binding published a ratio it never drew");
    CHECK_MSG(!tu.has("alt_hint") && !tu.has("alt_rr"),
              "a kept binding priced a baseline policy it never ran");
    CHECK_MSG(!tu.has("div_hint") && !tu.has("div_rr"),
              "a kept binding claimed a divergence it did not contest");
  }
  CHECK_MSG(kept >= 3, "a held binding wrote no priced keep (kept=" + num(kept) + ")");
  CHECK_MSG(chosen >= 1, "the first admit should have been a choice");

  // /stats counts CHOICES. Kept rows belong to the durable log, not to the
  // decision ledger, so `placements` still means what it meant before a keep
  // could be priced at all.
  const Value t = tuning_of(p);
  REQUIRE(t.has("placements"));
  const long long ledger = t.at("placements").at("total").as_int(0);
  CHECK_MSG(ledger <= chosen,
            "the /stats decision ledger counted kept rows: " + num(ledger) +
                " ledger vs " + num(chosen) + " choices");
  CHECK_EQ(l->terminate(), 0);
  CHECK_EQ(f.alpha.terminate(), 0);
  CHECK_EQ(f.beta.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

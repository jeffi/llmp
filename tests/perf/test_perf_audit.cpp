// perf.md §6 test_perf_audit — the M7.1 tuning audit (llmp-spec §5.3
// `perf.tuning`, decision #40) on a fake clock. The load-bearing properties:
//   * the tier freeze: below Config::measured NOTHING exists — no `audit`,
//     no `tuning`, no band keys; the snapshot dump carries none of those
//     substrings (a lower tier's /stats document is v0.5.0's byte-for-byte);
//   * evidence PROVENANCE: the three witness channels (client completion,
//     idle probe, vendor scoreboard) count separately and a probe never
//     passes as a live request;
//   * REJECTED evidence: noise-gate rejections, unattributed scoreboard
//     tokens and counter resets are counted, with the request-length
//     histograms riding beside them — "too short to measure" is visible;
//   * the innovation record: calibration is mirrored op-for-op against the
//     Kalman walk (the test_measured doctrine) — bias sign, consistency
//     below 1, n counting every fusion after each backend's first;
//   * the quote ledger: placements count by via, the quote arithmetic is
//     exact at round2, mismatched completions never misattribute, and the
//     stash is a capped FIFO (deaths cost arithmetic, never truth);
//   * the transition drain: trust up/lost and fit appearing fire ONCE per
//     edge — the ticker is the only drainer, reads never consume a transition.
#include <llmp/test/test.hpp>

#include <llmp/perf/perf.hpp>
#include <llmp/json/json.hpp>

#include <cmath>
#include <string>
#include <string_view>

using namespace llmp;
using namespace llmp::perf;

namespace {

const util::TimePoint t0 = util::TimePoint{};
util::TimePoint at(double seconds) {
  return t0 + std::chrono::duration_cast<util::Duration>(
                 std::chrono::duration<double>(seconds));
}
double secs(util::TimePoint a, util::TimePoint b) {
  return std::chrono::duration<double>(b - a).count();
}

Sample decode_ks(double tps, int64_t tokens, int ka, int ke) {
  Sample s;
  s.tps = tps;
  s.tokens = tokens;
  s.k_admit = ka;
  s.k_end = ke;
  return s;
}

Sample probe_sample(double tps, int64_t tokens) {
  Sample s = decode_ks(tps, tokens, 1, 1);
  s.probe = true;
  return s;
}

// The expectation side: perf.cpp's constants, written out (test_measured's
// pattern — if the code changes these, the exact comparisons fail and the
// doc paragraph must change too).
const double kL2 = 0.69314718055994530942;
const double kP = kL2 * kL2;                      // prior variance (ln 2)²
const double kQ = kP / 1800.0;                    // process noise per second
const double kR = std::log(1.4) * std::log(1.4);  // one-sample ln-variance

// Mirror of PerfModel's fuse, INCLUDING the innovation ledger the audit
// keeps (z − prediction, against s2⁺ + r).
struct Kal {
  bool has = false;
  double mu = 0.0, s2 = 0.0;
  util::TimePoint last{};
  uint64_t cal_n = 0;
  double cal_nu = 0.0, cal_nu2 = 0.0, cal_pred = 0.0;
  void fuse(double z, double r, double prior_level, util::TimePoint now) {
    if (!has) {
      mu = std::log(prior_level);
      s2 = kP;
      has = true;
    } else {
      const double age = secs(last, now);
      if (age > 0.0) s2 += kQ * age;
    }
    const double nu = z - mu;
    cal_n += 1;
    cal_nu += nu;
    cal_nu2 += nu * nu;
    cal_pred += s2 + r;
    const double g = s2 / (s2 + r);
    mu += g * (z - mu);
    s2 *= (1.0 - g);
    if (!(s2 > 0.0)) s2 = 1e-12;
    last = now;
  }
};

PerfModel::Config on_cfg() {
  PerfModel::Config c;
  c.measured = true;
  return c;
}
PerfModel::Config off_cfg() { return PerfModel::Config{}; }

PerfModel::TunePlacement place(std::string via, double price, double hint,
                               double rr, bool dh, bool dr) {
  PerfModel::TunePlacement p;
  p.via = std::move(via);
  p.price = price;
  p.alt_hint = hint;
  p.alt_rr = rr;
  p.div_hint = dh;
  p.div_rr = dr;
  return p;
}

}  // namespace

// ---------------------------------------------------------------------------
TEST(freeze_below_measured_no_audit_exists_anywhere) {
  // An OFF model and an ON model run the SAME traffic and decisions; the off
  // snapshot must not contain a single audit word, and every audit entry
  // point must be a silent no-op (counting stays gated even though nothing
  // renders it — the ledger is the render source).
  PerfModel off{off_cfg()}, on{on_cfg()};
  for (PerfModel* m : {&off, &on}) {
    m->set_measured_hint("solo", 40.0, "", 1);
    m->ingest("solo", decode_ks(41.0, 120, 1, 1), at(1.0));
    m->ingest("solo", decode_ks(41.0, 5, 1, 1), at(2.0));  // below the gate
    m->note_tune_placement("p1", place("belief", 50.0, 40.0, 25.0, true, true),
                           at(3.0));
    m->note_tune_done_quote("p1", "solo", 100);
    m->note_tune_migrated();
  }
  // The drain is the tier-gated one: the OFF model has no belief and no
  // gate, so it never says anything (the ON model's notes are the point of
  // the two cases below).
  CHECK_TRUE(off.drain_tune_notes(at(4.0)).empty());
  const std::string d_off = json::dump(off.snapshot_json(at(5.0)));
  for (const char* needle : {"\"tuning\"", "\"audit\"", "\"confidence\"",
                             "\"band_lo_tps\"", "avg_out", "lengths_used",
                             "calibration", "quote"})
    CHECK_TRUE(d_off.find(needle) == std::string::npos);

  const std::string d_on = json::dump(on.snapshot_json(at(5.0)));
  for (const char* needle : {"\"tuning\"", "\"audit\"", "\"confidence\"",
                             "\"band_lo_tps\"", "lengths_used"})
    CHECK_TRUE(d_on.find(needle) != std::string::npos);
}

// ---------------------------------------------------------------------------
TEST(provenance_three_witness_channels_count_apart) {
  PerfModel m{on_cfg()};
  m.set_measured_hint("solo", 10.0, "", 1);
  m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(1.0));   // client, k=1
  m.ingest("solo", decode_ks(20.0, 100, 2, 2), at(1.5));   // client, k=2
  m.ingest("solo", probe_sample(40.0, 100), at(2.0));      // probe (asked)
  m.observe_scoreboard("solo", 0, 0.0, at(3.0));           // baseline
  m.observe_activity("solo", 2, at(3.5));                  // k̄ = 2 attribution
  m.observe_scoreboard("solo", 128, 4000.0, at(4.0));      // scoreboard fuse
  const json::Value snap = m.snapshot_json(at(5.0));
  const json::Value& a = snap.at("backends").at("solo").at("audit");
  CHECK_EQ(a.at("samples").at("client").as_int(-1), int64_t{2});
  CHECK_EQ(a.at("samples").at("probe").as_int(-1), int64_t{1});
  // The scoreboard read MOVED with attribution: its fusion is the third
  // witness, counted apart — a probe never passes as a live request and the
  // vendor's arithmetic never passes as llmp's own observation. This also
  // proves the O2 observation actually reached the belief (the ledger
  // follows fusions, not reads).
  CHECK_EQ(a.at("samples").at("scoreboard").as_int(-1), int64_t{1});
}

// ---------------------------------------------------------------------------
TEST(rejected_evidence_and_length_histograms) {
  PerfModel m{on_cfg()};
  m.set_measured_hint("solo", 10.0, "", 1);
  m.ingest("solo", decode_ks(40.0, 19, 1, 1), at(1.0));    // gate is 20: rejected
  m.ingest("solo", decode_ks(40.0, 5000, 1, 1), at(2.0));  // big: used, bucket 5
  m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(3.0));   // used, bucket 2
  m.observe_scoreboard("solo", 100, 1000.0, at(4.0));
  m.observe_scoreboard("solo", 50, 500.0, at(5.0));        // DECREASE: reset
  const json::Value snap = m.snapshot_json(at(6.0));
  const json::Value& a = snap.at("backends").at("solo").at("audit");
  CHECK_EQ(a.at("rejected").at("noise_gate").as_int(-1), int64_t{1});
  CHECK_EQ(a.at("rejected").at("counter_resets").as_int(-1), int64_t{1});
  CHECK_EQ(a.at("rejected").at("unattributed").as_int(-7), int64_t{0});
  const json::Value& lu = a.at("lengths_used");
  const json::Value& lr = a.at("lengths_rejected");
  CHECK_EQ(lu.size(), 6u);
  CHECK_EQ(lr.size(), 6u);
  CHECK_EQ(lu.at(5).as_int(-1), int64_t{1});  // 5000 tok ≥ 4096
  CHECK_EQ(lu.at(2).as_int(-1), int64_t{1});  // 100 tok ∈ [64,256)
  CHECK_EQ(lr.at(0).as_int(-1), int64_t{1});  // 19 tok < 20
  // first sight of the scoreboard is NOT a reset (only a decrease counts) —
  // the two resets above: exactly one decrease happened.
  CHECK_EQ(a.at("rejected").at("counter_resets").as_int(-1), int64_t{1});
}

// ---------------------------------------------------------------------------
TEST(calibration_mirrors_the_innovations_exactly) {
  PerfModel m{on_cfg()};
  m.set_measured_hint("a", 10.0, "", 1);
  m.set_measured_hint("b", 10.0, "", 1);
  Kal ka, kb;
  // Same level for both, a constant observation ABOVE the hint: the beliefs
  // systematically UNDER-predict, so bias_pct must read positive; the
  // innovations shrink faster than the predicted variance, so consistency
  // lands below 1 (an honest filter is at 1, an overconfident one above).
  for (int i = 0; i < 6; ++i) {
    const util::TimePoint t = at(1.0 + 2.0 * i);
    m.ingest("a", decode_ks(20.0, 100, 1, 1), t);
    ka.fuse(std::log(20.0), kR, 10.0, t);
  }
  for (int i = 0; i < 4; ++i) {
    const util::TimePoint t = at(1.5 + 2.0 * i);
    m.ingest("b", decode_ks(21.0, 100, 1, 1), t);
    kb.fuse(std::log(21.0), kR, 10.0, t);
  }
  const json::Value cal = m.snapshot_json(at(13.0)).at("tuning").at("calibration");
  CHECK_EQ(cal.at("n").as_int(-1),
           static_cast<int64_t>(ka.cal_n + kb.cal_n));
  const double n = static_cast<double>(ka.cal_n + kb.cal_n);
  const double nu = (ka.cal_nu + kb.cal_nu) / n;
  const double want_bias = std::round((std::exp(nu) - 1.0) * 10000.0) / 100.0;
  CHECK(fabs(cal.at("bias_pct").as_double(999.0) - want_bias) < 1e-9);
  const double cons = (ka.cal_nu2 + kb.cal_nu2) / (ka.cal_pred + kb.cal_pred);
  CHECK(fabs(cal.at("consistency").as_double(999.0) -
             std::round(cons * 100.0) / 100.0) < 1e-9);
  CHECK_TRUE(cal.at("bias_pct").as_double(0.0) > 0.0);
  CHECK_TRUE(cal.at("consistency").as_double(9.0) < 1.0);
}

// ---------------------------------------------------------------------------
TEST(quote_arithmetic_matched_and_mismatched) {
  PerfModel m{on_cfg()};
  // (each check re-renders the snapshot: a Value borrowed from a temporary
  // snapshot is a dangling read — parse-to-a-name, the test_status lesson)
  auto q_of = [&m](const char* key) -> double {
    const json::Value snap = m.snapshot_json(at(9.0));
    const json::Value& r = snap.at("tuning").at("quote").at("tok_s");
    if (std::string(key) == "tuned") return r.at("tuned").as_double(0.0);
    if (std::string(key) == "hint") return r.at("hint").at("tok_s").as_double(0.0);
    return r.at("roundrobin").at("tok_s").as_double(0.0);
  };
  // A fully priced decision: 100 tok at 50 tok/s = 2000 ms tuned; the hint
  // box was worth 25 → 4000 ms; round-robin's pick 100 → 1000 ms.
  auto p1 = place("belief", 50.0, 25.0, 100.0, true, true);
  p1.backend = "solo";
  m.note_tune_placement("pA", p1, at(1.0));
  m.note_tune_done_quote("pA", "solo", 100);
  // A belief WITHOUT alternatives: prices tuned only, covers no quote.
  auto p2 = place("belief", 50.0, 0.0, 0.0, false, false);
  p2.backend = "solo";
  m.note_tune_placement("pB", p2, at(2.0));
  m.note_tune_done_quote("pB", "solo", 100);
  // A completion with NO placement (never stashed): silently unpriceable.
  m.note_tune_done_quote("pZ", "solo", 100);
  // A completion that names ANOTHER box than the one the decision was made
  // for (retry died elsewhere): the tokens did not decode where the prices
  // were struck — never misattribute. The entry stays stashed (the right
  // Done may still come for a later placement of the same session).
  auto p3 = place("hot", 50.0, 25.0, 0.0, true, false);
  p3.backend = "solo";
  m.note_tune_placement("pC", p3, at(3.0));
  m.note_tune_done_quote("pC", "elsewhere", 100);

  const json::Value snap = m.snapshot_json(at(9.0));
  const json::Value& t = snap.at("tuning");
  CHECK_EQ(t.at("placements").at("total").as_int(-1), int64_t{3});
  CHECK_EQ(t.at("placements").at("belief").as_int(-1), int64_t{2});
  CHECK_EQ(t.at("placements").at("hot").as_int(-1), int64_t{1});
  CHECK_EQ(t.at("disagreement").at("hint").as_int(-1), int64_t{2});
  CHECK_EQ(t.at("disagreement").at("roundrobin").as_int(-1), int64_t{1});
  CHECK_EQ(t.at("quote").at("tokens").as_int(-1), int64_t{200});
  CHECK(q_of("tuned") == 50.0);                  // 200 tok ÷ (2000+2000) ms
  // The alternative's quote reduces to ITS OWN priced score over the tokens
  // it covers (tokens ÷ (tokens/alt) = alt) — the arithmetic's own identity
  // check: a quote is the alternative's price, never a re-measurement.
  CHECK(q_of("hint") == 25.0);
  CHECK(q_of("roundrobin") == 100.0);            // 100 tok ÷ 1 s
  CHECK_EQ(t.at("quote").at("tok_s").at("hint").at("tokens").as_int(-1),
           int64_t{100});  // hint covers only the request that priced it
  CHECK_EQ(t.at("migrations").as_int(-7), int64_t{0});
}

TEST(quote_stash_is_a_capped_fifo) {
  PerfModel m{on_cfg()};
  for (int i = 0; i < 513; ++i) {  // cap is 512
    auto p = place("prior", 50.0, 0.0, 0.0, false, false);
    p.backend = "solo";
    m.note_tune_placement("s" + std::to_string(i), p, at(1.0));
  }
  // The FIRST placement was evicted to admit the 513th: its completion finds
  // no entry and must not move the quote ledger — with no completion priced,
  // the quote object does not exist at all (a ledger never quotes an empty
  // denominator).
  m.note_tune_done_quote("s0", "solo", 100);
  CHECK_TRUE(!m.snapshot_json(at(2.0)).at("tuning").has("quote"));
  // The 513th is alive: its completion prices.
  m.note_tune_done_quote("s512", "solo", 64);
  CHECK_EQ(m.snapshot_json(at(2.0)).at("tuning").at("quote").at("tokens").as_int(-7),
           int64_t{64});
}

// ---------------------------------------------------------------------------
TEST(drain_trust_edges_fire_once_per_crossing) {
  PerfModel m{on_cfg()};
  m.set_measured_hint("solo", 10.0, "", 1);
  CHECK_TRUE(m.drain_tune_notes(at(0.5)).empty());  // no belief: nothing to say
  m.ingest("solo", decode_ks(10.0, 100, 1, 1), at(1.0));  // one honest k=1 sample
  auto notes = m.drain_tune_notes(at(2.0));
  REQUIRE(notes.size() == 1u);  // the crossing itself, nothing else
  CHECK_TRUE(std::string_view(notes[0].kind) == "trust");
  CHECK_EQ(notes[0].backend, std::string("solo"));
  CHECK_TRUE(notes[0].b);
  CHECK_TRUE(m.drain_tune_notes(at(3.0)).empty());  // edge memory: no repeat
  // Silence decays n_eff through the Schmitt floor (3 for a once-trusted
  // belief): with s² = 0.192·kP after the sample, the crossing lands at
  // ≈255 s of silence — BEFORE the 300 s age gate, which is the outer bound,
  // not the usual path. Exactly one LOSS note, and the ticks around the
  // crossing stayed silent.
  CHECK_TRUE(m.drain_tune_notes(at(250.0)).empty());  // n_eff ≈ 3.03: holds
  notes = m.drain_tune_notes(at(260.0));              // n_eff ≈ 2.98: gone
  REQUIRE(notes.size() == 1u);
  CHECK_TRUE(std::string_view(notes[0].kind) == "trust");
  CHECK_TRUE(!notes[0].b);
  CHECK_TRUE(m.drain_tune_notes(at(400.0)).empty());
}

TEST(drain_fit_edge_fires_when_the_curve_appears) {
  PerfModel m{on_cfg()};
  m.set_measured_hint("solo", 40.0, "", 4);
  // Reciprocal-shaped fleet: k=1 at 40, k=2 at 20. The fit APPEARS when both
  // bins cross the hot gate (20 samples); before that the curve is the cold
  // 1/k and there is no shape to report.
  for (int i = 0; i < 19; ++i)
    m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(1.0 + i));
  for (int i = 0; i < 19; ++i)
    m.ingest("solo", decode_ks(20.0, 100, 2, 2), at(1.0 + i));
  {  // bins live, curve unfitted: the drain may carry the TRUST edge (these
     // samples inform the belief from the first one), never a fit.
    bool any_fit = false;
    for (const auto& n : m.drain_tune_notes(at(21.0)))
      if (std::string_view(n.kind) == "fit") any_fit = true;
    CHECK_TRUE(!any_fit);
  }
  m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(22.0));
  m.ingest("solo", decode_ks(20.0, 100, 2, 2), at(22.5));
  std::vector<PerfModel::TuneNote> fits;
  for (const auto& n : m.drain_tune_notes(at(23.0)))
    if (std::string_view(n.kind) == "fit") fits.push_back(n);
  REQUIRE(fits.size() == 1u);
  CHECK_TRUE(fits[0].b);
  // Two hot points at k=1 (40) and k=2 (20): the log-log slope is exactly
  // -1 ⇒ α = 1; past the UNPOPULATED knot the shape continues (a2 = a1,
  // perf.md §3), so both reported slopes read 1.
  CHECK(fabs(fits[0].v1 - 1.0) < 0.05);
  CHECK(fabs(fits[0].v2 - 1.0) < 0.05);
  // More of the SAME traffic: the slope wobbles, but not materially — the
  // ticker must not report a half-life of nothing happening.
  for (int i = 0; i < 6; ++i) {
    m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(24.0 + i));
    m.ingest("solo", decode_ks(20.0, 100, 2, 2), at(24.5 + i));
  }
  CHECK_TRUE(m.drain_tune_notes(at(31.0)).empty());
}

// ---------------------------------------------------------------------------
TEST(audit_key_appears_only_when_evidence_exists) {
  // The `audit` object follows the evidence, not the traffic: a backend with
  // a hint and nothing else has no ledger to show (the row itself is the
  // pre-audit shape, byte-identical to v0.5.0), while a box whose single
  // request was REJECTED by the noise gate already has a story — "knows
  // nothing because the traffic is too short to measure" is a different
  // statement from "knows nothing" (decision #40).
  PerfModel m{on_cfg()};
  m.set_measured_hint("shy", 10.0, "", 1);
  {
    const json::Value snap = m.snapshot_json(at(1.0));
    CHECK_TRUE(!snap.at("backends").at("shy").has("audit"));  // no evidence
    CHECK_TRUE(!snap.at("backends").at("shy").has("measured"));
  }
  m.ingest("shy", decode_ks(40.0, 5, 1, 1), at(2.0));  // below the gate
  const json::Value snap = m.snapshot_json(at(3.0));
  const json::Value& row = snap.at("backends").at("shy");
  REQUIRE(row.has("audit"));
  CHECK_EQ(row.at("audit").at("rejected").at("noise_gate").as_int(-1), int64_t{1});
  CHECK_EQ(row.at("audit").at("samples").at("client").as_int(-7), int64_t{0});
  CHECK_TRUE(!row.has("measured"));  // no belief: nothing to band about
}

TEST_MAIN()

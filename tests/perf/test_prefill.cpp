// perf.md §6 test_prefill — the #41 two-parameter prefill estimator
// (prompt_ms = intercept + slope·prompt_n, measured tier only) on a fake
// clock. The load-bearing properties pinned:
//   * the fit arithmetic OP-FOR-OP: the test mirrors the decayed sufficient
//     statistics and the normal-equation derive and demands BIT-IDENTICAL
//     answers (the test_measured / test_load_policy pattern);
//   * the half-life: at dt = half_life the old mass keeps weight exactly
//     0.5 and the new sample rides at full weight (n = 0.5·90 + 1 = 46, no
//     epsilon anywhere);
//   * the denial rules: a NEGATIVE intercept would SUBSIDISE moving, so it
//     kills BOTH reads (clamp-and-deny); zero-variance prompt_n yields no
//     slope; the prompt_ms underflow guard extends to the fit — garbage
//     that cannot reach the ratio never reaches the regression either;
//   * the gate ladder: fitted at 2× min_samples, the FLOOR read gated
//     harder at 2× again; below the fit gate at measured BOTH reads stay
//     false even when the ratio EWMA is hot — there is NO ratio fallback
//     at this tier;
//   * the freeze: measured=false keeps today's ratio path bit-identical,
//     prefill_floor false, and no fit state exists to render (substring
//     scan, the test_perf_audit doctrine);
//   * persistence: snapshot→load→snapshot byte-exact at age 0; a one-
//     half-life gap halves every sum EXACTLY (0.5 is a power of two, so
//     the derived slope/intercept survive bit-identically while the n
//     gate decays — the floor goes cold before the rate does); absent fit
//     keys load without ever fabricating a fit;
//   * THE DEFECT'S FIX: a warm-dominated workload (the live fleet's shape —
//     mass near the origin, leverage in the cold minority) on a box whose
//     truth is f = 400 ms, r = 5000 tok/s: the fit lands within 10% of the
//     TRUTH while the ungated ratio EWMA — run on the identical samples —
//     sits far below it. The estimator exists to disagree with the ratio.
#include <llmp/test/test.hpp>

#include <llmp/perf/perf.hpp>
#include <llmp/json/json.hpp>

#include <cmath>
#include <cstdint>
#include <string>

using namespace llmp;
using namespace llmp::perf;

namespace {

const util::TimePoint t0 = util::TimePoint{};
util::TimePoint at(double seconds) {
  return t0 + std::chrono::duration_cast<util::Duration>(
                 std::chrono::duration<double>(seconds));
}

Sample sample_of(int64_t prompt_n, double prompt_ms) {
  Sample s;
  s.tokens = 100;  // clears the noise gate; the decode side is not the subject
  s.tps = 40.0;
  s.k_admit = 1;
  s.k_end = 1;
  s.prompt_n = prompt_n;
  s.prompt_ms = prompt_ms;
  return s;
}

PerfModel::Config on_cfg(uint64_t min_samples = 20) {
  PerfModel::Config c;
  c.measured = true;
  c.min_samples = min_samples;
  return c;
}

// ---- the expectation side: perf.cpp's constants, written out --------------
// (the test_measured doctrine: if the code changes these, the exact
// comparisons below fail and the doc paragraph must change too.)
const double kHalfLife = 600.0;   // Config default slow half-life
const double kDenRel = 1e-12;     // kFitDenRel: the relative x-spread floor

// Mirror of PerfModel::feed_fit_locked + derive_fit_locked, op-for-op: same
// literals, same IEEE-754 operation order. The module computes ALL five
// candidate sums before committing any; this mirror must not clobber early.
struct FitMirror {
  double n = 0.0, sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
  util::TimePoint last{};
  void feed(double x, double y, util::TimePoint now) {
    double w = 1.0;
    if (n > 0.0) {
      const double dt = static_cast<double>(
                            std::chrono::duration_cast<util::Duration>(now - last)
                                .count()) /
                        1000.0;
      if (dt > 0.0) w = std::pow(0.5, dt / kHalfLife);
    }
    const double n1 = n * w + 1.0, sx1 = sx * w + x, sy1 = sy * w + y;
    const double sxx1 = sxx * w + x * x, sxy1 = sxy * w + x * y;
    n = n1; sx = sx1; sy = sy1; sxx = sxx1; sxy = sxy1;
    last = now;
  }
  bool derive(double min_prefill, double& slope, double& intercept) const {
    if (!(n >= min_prefill)) return false;
    const double den = n * sxx - sx * sx;
    if (!(den > kDenRel * n * sxx)) return false;
    slope = (n * sxy - sx * sy) / den;
    intercept = (sy - slope * sx) / n;
    if (!(slope > 0.0) || !(intercept >= 0.0)) return false;
    if (!std::isfinite(slope) || !std::isfinite(intercept)) return false;
    return true;
  }
};

// Mirror of Ewma::update on the SLOW leg only (the freeze test replays
// today's ratio path: alpha = 1 − 0.5^(dt/half_life), first sample seeds).
struct RatioMirror {
  double slow = 0.0, fast = 0.0;
  uint64_t samples = 0;
  util::TimePoint last{};
  void update(double v, util::TimePoint now) {
    if (samples == 0) { slow = v; fast = v; last = now; samples = 1; return; }
    const double dt = static_cast<double>(
                          std::chrono::duration_cast<util::Duration>(now - last)
                              .count()) /
                      1000.0;
    const double a_slow = dt <= 0.0 ? 0.0 : 1.0 - std::pow(0.5, dt / kHalfLife);
    const double a_fast =
        dt <= 0.0 ? 0.0 : 1.0 - std::pow(0.5, dt / 60.0);  // fast half-life
    slow += a_slow * (v - slow);
    fast += a_fast * (v - fast);
    last = now;
    ++samples;
  }
};

}  // namespace

// ---------------------------------------------------------------------------
TEST(fit_arithmetic_is_bit_identical_to_the_mirror) {
  // The module and the test-side mirror walk the SAME sample sequence; the
  // derived rate, floor and rendered n must agree to the last bit. Bit-
  // identity is safe here because the module replays the same IEEE-754
  // operations in the same order — the same claim test_measured makes of
  // the Kalman fuse.
  PerfModel m{on_cfg(10)};  // fit gate 20, floor gate 40
  FitMirror want;
  const int64_t xs[2] = {200, 1000};   // warm mass, cold leverage
  const double ys[2] = {500.0, 900.0};
  for (int i = 0; i < 72; ++i) {
    const util::TimePoint t = at(2.0 * static_cast<double>(i));
    m.ingest("s", sample_of(xs[i % 2], ys[i % 2]), t);
    want.feed(static_cast<double>(xs[i % 2]), ys[i % 2], t);
  }
  double slope = 0.0, intercept = 0.0;
  REQUIRE(want.derive(20.0, slope, intercept));  // the mirror fits…
  CHECK(fabs(slope - 0.5) < 0.5 * 0.02);         // …on a truth-shaped mix
  double v = 0.0, f = 0.0;
  REQUIRE(m.prefill_tps("s", v));
  REQUIRE(m.prefill_floor("s", f));  // n ≈ 66 ≥ 40: the floor gate holds too
  CHECK_EQ(v, 1000.0 / slope);       // EXACT, no epsilon
  CHECK_EQ(f, intercept / 1000.0);   // EXACT
  const json::Value snap = m.snapshot_json(at(150.0));
  const json::Value& pre = snap.at("backends").at("s").at("prefill");
  const double rn = std::round(want.n * 100.0) / 100.0;
  CHECK_EQ(pre.at("n").as_double(0.0), rn);  // rendered from the same bits
  CHECK_TRUE(pre.at("fitted").as_bool(false));
}

// ---------------------------------------------------------------------------
TEST(half_life_exactly_halves_the_fit_stats) {
  // 90 identical feeds at one instant (dt = 0 ⇒ no decay, counts grow —
  // idempotent-redelivery discipline), then ONE new point exactly one
  // half_life later: the old mass keeps weight EXACTLY 0.5, the newcomer
  // rides at full weight. Hand-rolled exact integers, no epsilons:
  //   n = 0.5·90 + 1 = 46;  sx = 0.5·90000 + 3000 = 48000;
  //   sy = 0.5·126000 + 2400 = 65400;  sxx = 0.5·9e7 + 9e6 = 5.4e7;
  //   sxy = 0.5·1.26e8 + 7.2e6 = 7.02e7.
  // Derived by the normal equations (also exact in binary: every quotient
  // below is an integer or a power-of-two ratio):
  //   den = 46·5.4e7 − 48000² = 1.8e8;  slope = 9e7/1.8e8 = 0.5 ms/token;
  //   intercept = (65400 − 24000)/46 = 900 ms.
  PerfModel m{on_cfg()};  // default gates: fitted at 40, floor at 80
  for (int i = 0; i < 90; ++i) m.ingest("s", sample_of(1000, 1400.0), t0);
  m.ingest("s", sample_of(3000, 2400.0), at(600.0));
  double v = 0.0, f = 0.0;
  CHECK_FALSE(m.prefill_floor("s", f));  // n = 46 < 80: floor stays cold
  REQUIRE(m.prefill_tps("s", v));
  CHECK_EQ(v, 2000.0);  // the half-life-weighted slope, EXACT
  const json::Value snap = m.snapshot_json(at(600.0));
  const json::Value& pre = snap.at("backends").at("s").at("prefill");
  CHECK_EQ(pre.at("n").as_double(0.0), 46.0);    // 0.5·90 + 1, to the bit
  CHECK_EQ(pre.at("sx").as_double(0.0), 48000.0);
  CHECK_EQ(pre.at("sxx").as_double(0.0), 5.4e7);
  CHECK_EQ(pre.at("sxy").as_double(0.0), 7.02e7);
  CHECK_EQ(pre.at("floor_ms").as_double(0.0), 900.0);
  CHECK_TRUE(pre.at("fitted").as_bool(false));
  CHECK_TRUE(pre.at("hot").as_bool(false));  // the ratio Ewma rides along,
  // fed at this tier too (observability): 714.28… blended 50/50 toward the
  // newcomer's 1250 at exactly one half-life ⇒ 982.14.
  CHECK_EQ(pre.at("tps").as_double(0.0), 982.14);
}

// ---------------------------------------------------------------------------
TEST(negative_intercept_denies_both_reads_zero_intercept_answers) {
  // Points above the fit line at the low end (1000→500, 2000→1500) drive
  // the LS line through the origin and BELOW it at x = 0:
  //   n = 6, sx = 9000, sy = 6000, sxx = 1.5e7, sxy = 1.05e7 ⇒
  //   den = 9e6, slope = 1.0, intercept = (6000 − 9000)/6 = −500 ms.
  // A negative floor would SUBSIDISE moving (the score would bill a box
  // for less than nothing per turn), so the fit is unfitted: clamp-and-
  // deny, pinned. All feeds ride one instant so n is exactly 6 (≥ 4 =
  // 2×min_samples): the denial is the intercept's, not the gate's.
  PerfModel m{on_cfg(2)};  // fit gate 4, floor gate 8
  for (int i = 0; i < 3; ++i) m.ingest("neg", sample_of(1000, 500.0), t0);
  for (int i = 0; i < 3; ++i) m.ingest("neg", sample_of(2000, 1500.0), t0);
  double v = 0.0, f = 0.0;
  CHECK_FALSE(m.prefill_tps("neg", v));    // no rate from an impossible fit —
  CHECK_FALSE(m.prefill_floor("neg", f));  // and no negative floor, ever
  CHECK_FALSE(m.prefill_floor("ghost", f));
  const json::Value snap = m.snapshot_json(at(1.0));
  const json::Value& pre = snap.at("backends").at("neg").at("prefill");
  CHECK_FALSE(pre.at("fitted").as_bool(true));
  CHECK_EQ(pre.at("floor_ms").as_double(-1.0), 0.0);  // never rendered negative
  CHECK_EQ(pre.at("n").as_double(0.0), 6.0);          // the evidence is shown
  FitMirror want;
  for (int i = 0; i < 3; ++i) want.feed(1000.0, 500.0, t0);
  for (int i = 0; i < 3; ++i) want.feed(2000.0, 1500.0, t0);
  double slope = 1.0, intercept = 1.0;  // op-for-op: the mirror denies too
  CHECK_FALSE(want.derive(4.0, slope, intercept));
  CHECK_EQ(slope, 1.0);      // the line itself —
  CHECK_EQ(intercept, -500.0);  // — precisely what the gate refuses to bill

  // The boundary the other way: y ≡ 0.5x (points (1000,500),(2000,1000))
  // fits to intercept EXACTLY 0 — a box that pays no measurable floor is a
  // legitimate truth, not a denial: the rate answers 2000 tok/s and the
  // floor read answers 0.0 s. 8 feeds at one instant: n = 8 ≥ 8 = the
  // floor gate, den = 1.6e7, slope = 0.5, intercept = 0.
  for (int i = 0; i < 4; ++i) m.ingest("zero", sample_of(1000, 500.0), t0);
  for (int i = 0; i < 4; ++i) m.ingest("zero", sample_of(2000, 1000.0), t0);
  REQUIRE(m.prefill_tps("zero", v));
  CHECK_EQ(v, 2000.0);
  REQUIRE(m.prefill_floor("zero", f));
  CHECK_EQ(f, 0.0);
}

// ---------------------------------------------------------------------------
TEST(zero_variance_prompt_n_and_underflow_never_fit) {
  // (a) Constant prompt_n, any prompt_ms: den = n·Σx² − (Σx)² is zero by
  // identity (exactly 0.0 here, integers under 2^53), and the relative
  // epsilon is what saves the REAL-data twin, where the same identity
  // survives only as cancellation dust. No spread ⇒ no slope ⇒ both false.
  PerfModel m{on_cfg(2)};  // fit gate 4: the n gate is open on purpose
  for (int i = 0; i < 3; ++i) m.ingest("flat", sample_of(1000, 900.0), t0);
  for (int i = 0; i < 3; ++i) m.ingest("flat", sample_of(1000, 1100.0), t0);
  double v = 0.0, f = 0.0;
  CHECK_FALSE(m.prefill_tps("flat", v));
  CHECK_FALSE(m.prefill_floor("flat", f));
  CHECK_FALSE(m.snapshot_json(at(1.0))
                   .at("backends")
                   .at("flat")
                   .at("prefill")
                   .at("fitted")
                   .as_bool(true));

  // (b) The underflow guard extends to the fit: prompt_ms = 1e-323 makes
  // sec = ms/1000 UNDERFLOW to 0.0 — the sample may not reach the ratio
  // (UBSan float-divide-by-zero) and it may not reach the regression
  // either: SAME guard, so the fit is never fed (n stays 0.0, reads false).
  for (int i = 0; i < 6; ++i) {
    Sample bad = sample_of(int64_t{4000000000000000000}, 1e-323);
    bad.tokens = 0;  // keep the gen-stats clean, like test_perf's twin
    m.ingest("under", bad, at(10.0 + static_cast<double>(i)));
  }
  CHECK_FALSE(m.prefill_tps("under", v));
  CHECK_FALSE(m.prefill_floor("under", f));
  CHECK_EQ(m.snapshot_json(at(20.0))
               .at("backends")
               .at("under")
               .at("prefill")
               .at("n")
               .as_double(-1.0),
           0.0);

  // (c) prompt_ms = 1e-320 ⇒ sec = 1e-323 > 0: the ratio path divides and
  // its quotient OVERFLOWS to +inf — the Ewma finiteness gate rejects it
  // (test_perf's nonfinite_samples_cannot_poison). The fit may ingest the
  // raw (x, y) — and must still refuse to answer: the x-leverage monster
  // is a single point, and a single point is exactly what the den epsilon
  // and the n ≥ 6 gate were built to deny.
  for (int i = 0; i < 5; ++i) {
    Sample bad = sample_of(int64_t{4000000000000000000}, 1e-320);
    bad.tokens = 0;
    m.ingest("over", bad, at(30.0 + static_cast<double>(i)));
  }
  CHECK_FALSE(m.prefill_tps("over", v));
  CHECK_FALSE(m.prefill_floor("over", f));
}

// ---------------------------------------------------------------------------
TEST(gate_ladder_floor_harder_than_rate_rate_overrides_default) {
  // Derived ladder at min_samples = 10: fitted at 20, floor at 40. All
  // feeds ride one instant, so n == the sample count exactly — the gate
  // boundaries are tested, not decayed past them. The alternating
  // (200,500)/(1000,900) mix fits slope 0.5 / intercept 400 from any
  // count, so every gate decision below is the GATE's, not the data's.
  auto feed = [](PerfModel& m, const char* name, int k) {
    for (int i = 0; i < k; ++i)
      m.ingest(name, sample_of(i % 2 ? 1000 : 200, i % 2 ? 900.0 : 500.0), t0);
  };
  PerfModel m{on_cfg(10)};
  double v = 0.0, f = 0.0;

  feed(m, "mid", 30);  // between the gates: the rate answers, the floor does not
  CHECK_TRUE(m.prefill_tps("mid", v));
  CHECK_FALSE(m.prefill_floor("mid", f));

  feed(m, "at40", 40);  // the floor gate opens exactly at 2×20
  CHECK_TRUE(m.prefill_tps("at40", v));
  CHECK_TRUE(m.prefill_floor("at40", f));
  CHECK_EQ(f, 0.4);  // 400 ms, exactly (slope 0.5 · 600 mean… both points
  CHECK_EQ(v, 2000.0);  // lie on y = 400 + 0.5x, so any mix fits exactly)

  // Below min_samples_prefill BOTH reads are false at measured — even
  // though the ratio Ewma is hot (19 ≥ min_samples = 10, slow = 400 and
  // burning). This is the no-ratio-fallback rule: the tier would rather
  // say nothing than price the mix-converged number.
  feed(m, "low", 19);
  CHECK_FALSE(m.prefill_tps("low", v));
  CHECK_FALSE(m.prefill_floor("low", f));
  CHECK_EQ(m.snapshot_json(at(1.0))
               .at("backends")
               .at("low")
               .at("prefill")
               .at("tps")
               .as_double(0.0),
           400.0);  // the ratio is HOT right there… and unused

  // Explicit config outranks the derived ladder: gate 3 (floor 6) fits
  // with 5 samples, where the derived 2×min_samples = 40 would stay mute.
  PerfModel::Config c = on_cfg(20);
  c.min_samples_prefill = 3;
  PerfModel o{c};
  feed(o, "own", 5);
  CHECK_TRUE(o.prefill_tps("own", v));
  CHECK_FALSE(o.prefill_floor("own", f));  // derived floor gate = 2×3 = 6
  feed(o, "own", 1);
  CHECK_TRUE(o.prefill_floor("own", f));   // the 6th sample opens it
}

// ---------------------------------------------------------------------------
TEST(freeze_measured_off_is_today_bit_for_bit) {
  // The identical traffic through a measured=false model: the ratio path
  // replayed op-for-op must come back BIT-IDENTICAL, prefill_floor is
  // false even where an on-model fit would answer, and NO fit state may
  // exist anywhere in the document (the snapshot is the render source —
  // absent keys mean absent state).
  const int kN = 46;
  const int64_t xs[2] = {200, 1000};
  const double ys[2] = {500.0, 900.0};
  PerfModel off;  // default Config: measured = false
  RatioMirror want;
  for (int i = 0; i < kN; ++i) {
    const util::TimePoint t = at(1.0 + 3.0 * static_cast<double>(i));
    const Sample s = sample_of(xs[i % 2], ys[i % 2]);
    off.ingest("s", s, t);
    want.update(static_cast<double>(s.prompt_n) / (s.prompt_ms / 1000.0), t);
  }
  double v = 0.0, f = 0.0;
  REQUIRE(want.samples >= 20);
  REQUIRE(off.prefill_tps("s", v));
  CHECK_EQ(v, want.slow);  // EXACTLY today's ratio EWMA
  CHECK_FALSE(off.prefill_floor("s", f));  // no floor exists to read

  // Same traffic through the ON model — positive control for the scan:
  // the fit keys DO appear there, so their absence below is a statement.
  PerfModel on{on_cfg()};
  for (int i = 0; i < kN; ++i)
    on.ingest("s", sample_of(xs[i % 2], ys[i % 2]), at(1.0 + 3.0 * i));
  const std::string d_on = json::dump(on.snapshot_json(at(200.0)));
  CHECK_TRUE(d_on.find("floor_ms") != std::string::npos);
  CHECK_TRUE(d_on.find("\"sxx\"") != std::string::npos);

  const std::string d_off = json::dump(off.snapshot_json(at(200.0)));
  for (const char* needle : {"floor_ms", "\"fitted\"", "\"n\"", "\"sx\"",
                             "\"sy\"", "\"sxx\"", "\"sxy\""})
    CHECK_TRUE(d_off.find(needle) == std::string::npos);
}

// ---------------------------------------------------------------------------
TEST(persistence_roundtrip_exact_and_age_discounted) {
  // The truth this state file carries: y = 400 ms + 0.5 ms/token·x, fed as
  // EXACT integers at ONE non-zero instant (t0 is the never-seen sentinel
  // for age_s, and age is exactly what this test ages) so every statistic, every derived value
  // and every rendered round2 is exact in binary:
  //   n = 80, sx = 48000, sy = 56000, sxx = 4.16e7, sxy = 4e7 ⇒
  //   slope = 0.5 (EXACT: 5.12e8/1.024e9), intercept = 400 (EXACT).
  // Gates: fitted at 40, floor at 80 — the source model sits exactly on
  // the floor gate; one half-life of age halves n to 40 and takes the
  // floor cold while the rate keeps answering with BIT-IDENTICAL numbers
  // (a uniform 0.5 discount cancels in both quotients, and 0.5 is a power
  // of two so nothing even rounds).
  PerfModel src{on_cfg()};
  for (int i = 0; i < 80; ++i)
    src.ingest("s", sample_of(i % 2 ? 1000 : 200, i % 2 ? 900.0 : 500.0), at(100.0));
  double v = 0.0, f = 0.0;
  REQUIRE(src.prefill_tps("s", v));
  REQUIRE(src.prefill_floor("s", f));
  CHECK_EQ(v, 2000.0);
  CHECK_EQ(f, 0.4);
  const json::Value snap = src.snapshot_json(at(100.0));  // age 0
  const json::Value& pre = snap.at("backends").at("s").at("prefill");
  CHECK_EQ(pre.at("n").as_double(0.0), 80.0);
  CHECK_EQ(pre.at("sx").as_double(0.0), 48000.0);
  CHECK_EQ(pre.at("sxx").as_double(0.0), 4.16e7);
  CHECK_EQ(pre.at("sxy").as_double(0.0), 4e7);
  CHECK_EQ(pre.at("floor_ms").as_double(0.0), 400.0);
  CHECK_TRUE(pre.at("fitted").as_bool(false));

  {  // fresh restart: the prefill area round-trips BYTE-EXACT and the reads
     // are identical to the bit. (The comparison is scoped to `prefill`
     // because the audit blocks — avg_out, band, sigma — are age-lossy by
     // pre-existing design: their durability is the JSONL, not the state.)
    PerfModel m{on_cfg()};
    CHECK_TRUE(m.load_json(snap, at(100.0), util::Duration(7 * 24 * 3600 * 1000)));
    CHECK_TRUE(m.prefill_tps("s", v));
    CHECK_EQ(v, 2000.0);
    CHECK_TRUE(m.prefill_floor("s", f));
    CHECK_EQ(f, 0.4);
    const json::Value snap2 = m.snapshot_json(at(100.0));
    CHECK_EQ(json::dump(snap2.at("backends").at("s").at("prefill")),
             json::dump(pre));
  }
  {  // the document is one half-life old: every sum halves EXACTLY, the
     // derived slope/intercept are age-invariant, the floor gate (80) has
     // decayed shut while the rate gate (40) holds at n = 40 exactly
    const json::Value old = src.snapshot_json(at(700.0));
    PerfModel m{on_cfg()};
    CHECK_TRUE(m.load_json(old, at(700.0), util::Duration(7 * 24 * 3600 * 1000)));
    const json::Value snap_old = m.snapshot_json(at(700.0));  // NAMED: at() borrows
    const json::Value& p2 = snap_old.at("backends").at("s").at("prefill");
    CHECK_EQ(p2.at("n").as_double(0.0), 40.0);    // 80 · 0.5^(600/600)
    CHECK_EQ(p2.at("sx").as_double(0.0), 24000.0);
    CHECK_EQ(p2.at("sxx").as_double(0.0), 2.08e7);
    CHECK_EQ(p2.at("sxy").as_double(0.0), 2e7);
    CHECK_TRUE(p2.at("fitted").as_bool(false));   // slope/intercept survive
    CHECK_TRUE(m.prefill_tps("s", v));
    CHECK_EQ(v, 2000.0);                          // bit-identical, as derived
    CHECK_FALSE(m.prefill_floor("s", f));         // confidence aged out
  }
  {  // the M6b interop contract, both directions:
     // (a) a pre-#41 document (no fit keys at all) loads into a measured
     // model and simply has NO FIT — the ratio row seeds, nothing fabricates
     // a slope. (b) the SAME #41 document loaded into a measured=false model
     // keeps the ratio path (today's value) and renders no fit keys — the
     // extra keys are ignored, no state kept.
    json::Value pre41 = json::Value::object();
    json::Value be = json::Value::object();
    be["age_s"] = json::Value(0.0);
    json::Value pf = json::Value::object();
    pf["samples"] = json::Value(int64_t{80});
    pf["tps"] = json::Value(400.0);
    pf["hot"] = json::Value(true);
    be["prefill"] = std::move(pf);
    json::Value backends = json::Value::object();
    backends["s"] = std::move(be);
    pre41["backends"] = std::move(backends);
    PerfModel m_on{on_cfg()};
    CHECK_TRUE(m_on.load_json(pre41, at(100.0), util::Duration(86400 * 1000)));
    CHECK_FALSE(m_on.prefill_tps("s", v));  // no statistics ⇒ no fit, and
    CHECK_FALSE(m_on.prefill_floor("s", f));  // NO ratio fallback at measured
    PerfModel m_off{};
    CHECK_TRUE(m_off.load_json(snap, at(100.0), util::Duration(86400 * 1000)));
    CHECK_TRUE(m_off.prefill_tps("s", v));
    CHECK_EQ(v, 400.0);  // ratio Ewma seeded and served: today's behavior
    CHECK_FALSE(m_off.prefill_floor("s", f));
    const std::string d = json::dump(m_off.snapshot_json(at(100.0)));
    CHECK_TRUE(d.find("floor_ms") == std::string::npos);  // no fit state kept
  }
}

// ---------------------------------------------------------------------------
TEST(the_fit_lands_on_the_truth_the_ratio_sits_far_below_it) {
  // The defect, end to end, on the live fleet's SHAPE (workplan §1/step 0):
  // a box whose truth is f = 400 ms, r = 5000 tok/s (0.2 ms/token) takes a
  // warm-dominated conversation workload — 54 warm turns at 150 uncached
  // tokens and 46 cold turns at 1000 — every point exactly on the truth
  // line y = 400 + 0.2x, arriving 1 s apart (so the slow EWMA genuinely
  // lags and the decay genuinely weights, like traffic).
  // The ungated ratio answers prompt_n/prompt_ms ≈ 163 tok/s warm, 1667
  // cold, and its EWMA converges toward the MIX — a few hundred tok/s on a
  // box that prefills at 5000: `t_pre` overcharged ~6×, exactly where there
  // is most to re-prefill. The fit sees the same 100 samples and must
  // answer the TRUTH: rate within 10% of 5000 tok/s, floor within 10% of
  // 0.4 s. This test FAILS if the fit degenerates into the ratio — the
  // estimator exists to disagree with it, and here it does, by 4×+.
  auto traffic = [](PerfModel& m) {
    for (int i = 0; i < 100; ++i) {
      const bool cold = (i % 100) >= 54;  // warm mass first, cold minority
      const int64_t x = cold ? 1000 : 150;
      const double y = 400.0 + 0.2 * static_cast<double>(x);  // the truth line
      m.ingest("box", sample_of(x, y), at(static_cast<double>(i)));
    }
  };
  PerfModel on{on_cfg()};  // default gates: fitted at 40, floor at 80
  traffic(on);
  double v = 0.0, f = 0.0;
  REQUIRE(on.prefill_tps("box", v));
  CHECK(fabs(v - 5000.0) < 5000.0 * 0.10);   // the TRUTH, not the mix
  REQUIRE(on.prefill_floor("box", f));       // n ≈ 93 ≥ 80: floor answers too
  CHECK(fabs(f - 0.4) < 0.4 * 0.10);

  PerfModel off;  // today's estimator, identical samples, byte-frozen tier
  traffic(off);
  double rv = 0.0;
  REQUIRE(off.prefill_tps("box", rv));       // ratio hot: 100 samples ≥ 20 …
  CHECK(rv < 1200.0);                        // … and it sits far under truth —
  CHECK(rv < 0.5 * v);                       // the fit is NOT the ratio, 4×+
  CHECK_FALSE(off.prefill_floor("box", f));  // no floor below the tier

  const json::Value snap = on.snapshot_json(at(100.0));
  const json::Value& pre = snap.at("backends").at("box").at("prefill");
  CHECK_TRUE(pre.at("fitted").as_bool(false));
  CHECK(pre.at("floor_ms").as_double(0.0) > 360.0 &&
        pre.at("floor_ms").as_double(0.0) < 440.0);
  // The rendered `tps` is still the RATIO (observability kept honest: the
  // /stats row shows both answers, and the gap between them IS the defect.)
  CHECK(pre.at("tps").as_double(0.0) < 1200.0);
  CHECK(pre.at("n").as_double(0.0) > 80.0);
}

TEST_MAIN()

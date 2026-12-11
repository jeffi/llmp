// perf.md §6 test_measured — the M7 measured submodel on a fake clock
// (llmp-spec §7.1/§5.6, decision #39). The load-bearing properties pinned:
//   * the Kalman arithmetic EXACTLY — the test replicates the belief update
//     op-for-op and demands bit-identical answers (the test_load_policy
//     pattern, one floor up);
//   * the trust gate: n_eff ≥ 5 (one honest k=1 sample is worth 5.2 — the
//     measured tier trusts where the 20-sample hot gate still shrugs),
//     Schmitt hold to 3, silence demotes while the 300 s age gate is still
//     open, and re-observation re-opens the gate;
//   * O2 (scoreboard): vendor counters are PER-SLOT seconds, so Δout ÷ Δdecode
//     IS a per-slot rate; the curve ratio at llmp's own time-weighted k̄
//     inverts it to solo; token mass weights the observation; a counter
//     DECREASE = restart ⇒ baseline reset (never a negative sample); tokens
//     with no k̄ attribution are DISCARDED; and O2 reaches below the noise
//     gate O1 never sees;
//   * the curve layer: hot-bin fits recover flat (α=0) and reciprocal (α≈1)
//     and extrapolate past the knot; classes pool the SHAPE, an explicit
//     class also centers the level prior (pool_level);
//   * snapshot `measured` keys + a load round-trip, absent-key tolerance,
//     and hints that never clobber a posterior.
#include <llmp/test/test.hpp>

#include <llmp/perf/perf.hpp>

#include <cmath>
#include <string>

using namespace llmp;
using namespace llmp::perf;

namespace {

const util::TimePoint t0 = util::TimePoint{};
util::TimePoint at(double seconds) {
  return t0 + std::chrono::duration_cast<util::Duration>(
                 std::chrono::duration<double>(seconds));
}

Sample decode_ks(double tps, int64_t tokens, int ka, int ke) {
  Sample s;
  s.tps = tps;
  s.tokens = tokens;
  s.k_admit = ka;
  s.k_end = ke;
  return s;
}

// ---- the expectation side: perf.cpp's constants, written out --------------
// The test IS the documentation check: if the code changes these, the exact
// comparisons below fail and the doc paragraph in perf.md §3 must change too.
const double kL2 = 0.69314718055994530942;
const double kP = kL2 * kL2;                      // prior variance (ln 2)²
const double kQ = kP / 1800.0;                    // process noise per second
const double kR = std::log(1.4) * std::log(1.4);  // one-sample ln-variance

double secs(util::TimePoint a, util::TimePoint b) {
  return std::chrono::duration<double>(b - a).count();
}

// Mirror of PerfModel's fuse: lazy prior, random-walk prediction, K = s²/(s²+r).
struct Kal {
  bool has = false;
  double mu = 0.0, s2 = 0.0;
  util::TimePoint last{};
  void fuse(double z, double r, double prior_level, util::TimePoint now) {
    if (!has) {
      mu = std::log(prior_level);
      s2 = kP;
      has = true;
    } else {
      const double age = secs(last, now);
      if (age > 0.0) s2 += kQ * age;
    }
    const double g = s2 / (s2 + r);
    mu += g * (z - mu);
    s2 *= (1.0 - g);
    if (!(s2 > 0.0)) s2 = 1e-12;
    last = now;
  }
  double projected_s2(util::TimePoint now) const {
    const double age = secs(last, now);
    return s2 + kQ * (age > 0.0 ? age : 0.0);
  }
};

// Mirror of the model's O2 pipeline (baseline + k̄ integrator + the per-slot
// inversion through the curve ratio r(kbar) = kbar^-a, `a` the fitted or
// default exponent), op-for-op: the exactness tests replay these z/var into
// `Kal` and demand bit-identical answers.
struct O2Mirror {
  bool seen = false, sb = false;
  int last = 0;
  util::TimePoint since{};
  double num = 0.0, den = 0.0;
  int64_t out = 0;
  double dec = 0.0;
  void activity(int a, util::TimePoint now) {
    a = a > 0 ? a : 0;
    if (!seen) {
      seen = true;
      last = a;
      since = now;
      return;
    }
    const double dt = secs(since, now);
    if (dt <= 0.0) return;
    num += static_cast<double>(last) * dt;
    den += dt;
    last = a;
    since = now;
  }
  // True iff this read fuses; z and var receive the observation.
  bool scoreboard(int64_t o, double d, double a_exp, double& z, double& var,
                  double& solo_out) {
    if (!sb || o < out || d < dec) {  // restart / first sight: re-baseline
      sb = true;
      out = o;
      dec = d;
      num = den = 0.0;
      return false;
    }
    const int64_t d_out = o - out;
    const double d_dec = d - dec;
    if (d_out < 1 || !(d_dec > 0.0)) return false;
    const double kbar = den > 0.0 ? num / den : static_cast<double>(last);
    out = o;
    dec = d;
    num = den = 0.0;
    if (!(kbar >= 1.0)) return false;  // no attribution: discarded
    const double agg = static_cast<double>(d_out) / (d_dec / 1000.0);
    const double r = std::pow(kbar, -a_exp);  // per-slot ÷ per-slot: kbar
    const double solo = agg / r;              // cancels, the ratio remains
    z = std::log(solo);
    var = kR / std::max(1.0, static_cast<double>(d_out) / 64.0);
    solo_out = solo;
    return true;
  }
};

// The measured submodel is OFF by default (tier gate, §7.1 freeze): every
// case here opts in exactly as main.cpp does at --tune=measured.
PerfModel::Config on_cfg() {
  PerfModel::Config c;
  c.measured = true;
  return c;
}

bool rate(PerfModel& m, const std::string& b, int k, util::TimePoint now,
          double& tps, double& sig) {
  return m.measured_rate(b, k, now, tps, sig);
}

}  // namespace

TEST(prior_seed_and_the_first_honest_sample_latches_trust) {
  PerfModel m{on_cfg()};
  m.set_measured_hint("solo", 10.0, "", 1);
  double v = 0.0, sig = 0.0;
  CHECK_FALSE(rate(m, "solo", 1, t0, v, sig));     // nothing observed: no answer
  CHECK_FALSE(rate(m, "unknown", 1, t0, v, sig));  // unknown backend: no answer

  Kal want;
  // z = ln(tps) − ln r(1); k=1 ⇒ ratio 1 regardless of any fit.
  want.fuse(std::log(40.0), kR, 10.0, at(1.0));
  m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(1.0));
  REQUIRE(rate(m, "solo", 1, at(1.0), v, sig));
  CHECK_EQ(v, std::exp(want.mu));  // EXACT doubles, no epsilon
  CHECK_EQ(sig, std::sqrt(want.projected_s2(at(1.0))));
  // n_eff after ONE sample = (ln2)²/s² = 1 + (ln2)²/ln(1.4)² = 5.24 ≥ 5:
  // the trust gate opens where the hot gate (20 samples) is not even warm —
  // this is the measured tier's whole point, pinned arithmetically.
  CHECK(kP / want.projected_s2(at(1.0)) >= 5.0);

  // Steady input ⇒ the belief converges to the truth at every k.
  for (int i = 0; i < 400; ++i) {
    want.fuse(std::log(40.0), kR, 10.0, at(1.25 * static_cast<double>(i)));
    m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(1.25 * static_cast<double>(i)));
  }
  REQUIRE(rate(m, "solo", 1, at(499.0), v, sig));
  CHECK(fabs(v - 40.0) < 40.0 * 0.01);  // within 1% of the truth
  CHECK_EQ(sig, std::sqrt(want.projected_s2(at(499.0))));
}

TEST(age_violation_demotes_immediately) {
  PerfModel m{on_cfg()};
  m.set_measured_hint("solo", 10.0, "", 1);
  for (int i = 0; i < 40; ++i) m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(i));
  double v = 0.0, sig = 0.0;
  CHECK_TRUE(rate(m, "solo", 1, at(39.0 + 299.0), v, sig));   // age 299 s: open
  CHECK_FALSE(rate(m, "solo", 1, at(39.0 + 301.0), v, sig));  // 301 s: shut
}

TEST(schmitt_hold_demote_and_reopen) {
  PerfModel m{on_cfg()};
  m.set_measured_hint("solo", 10.0, "", 1);
  double v = 0.0, sig = 0.0;

  // A k>1 sample on an UNFITTED curve pays the extra (ln 2)² of inversion
  // noise, so a single 20 tok/s k=2 sample leaves n_eff ≈ 3.15: below the
  // gate (5) and below even the Schmitt hold (3.0 exactly would be the
  // boundary — one sample must NOT answer here, pinned).
  m.ingest("solo", decode_ks(20.0, 100, 2, 2), at(1.0));
  CHECK_FALSE(rate(m, "solo", 2, at(1.0), v, sig));

  // One k=1 sample LATCHES (n_eff 5.24). Silence then pushes n_eff below 5
  // (Schmitt hold must answer at 20 s), below 3 by ~258 s (demote while the
  // 300 s age gate is still open — the demotion is n_eff's doing), and fresh
  // samples must re-open the gate.
  m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(1000.0));
  REQUIRE(rate(m, "solo", 1, at(1000.0), v, sig));
  CHECK_TRUE(rate(m, "solo", 1, at(1020.0), v, sig));  // n_eff ≈ 4.95 < 5 but
                                                       // latched ≥ 3: answers
  CHECK_FALSE(rate(m, "solo", 1, at(1270.0), v, sig));  // n_eff < 3 by age 270 s
  bool retook = false;
  for (int i = 0; i < 3; ++i) {
    m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(1271.0 + static_cast<double>(i)));
    retook = rate(m, "solo", 1, at(1273.0), v, sig);
  }
  CHECK_TRUE(retook);                              // re-observation re-latches
  CHECK(v > 40.0 * 0.5 && v < 40.0 * 2.0);         // still the same world
}

TEST(o2_fuses_the_scoreboard_delta_exactly) {
  PerfModel m{on_cfg()};
  m.set_measured_hint("solo", 10.0, "", 1);
  O2Mirror want;
  // Baseline read FIRST (a first sight only baselines): every k̄ window is
  // then covered by gauge samples that came after it — the integrator never
  // guesses intervals it did not observe.
  double z = 0.0, var = 0.0, solo = 0.0;  // (the baseline call writes neither)
  CHECK_FALSE(want.scoreboard(0, 0.0, 1.0, z, var, solo));  // baseline only
  m.observe_scoreboard("solo", 0, 0.0, t0);
  for (int i = 0; i < 5; ++i) {
    m.observe_activity("solo", 2, at(1.0 * i));
    want.activity(2, at(1.0 * i));
  }
  m.observe_activity("solo", 0, at(5.0));  // [4,5) carries active 2
  want.activity(0, at(5.0));               // ⇒ k̄ over [0,5] = 2 exactly
  Kal kal;
  // The moved read: Δout 128 over Δdec 2000 ms ⇒ 64 tok/s PER SLOT (the
  // counters are slot-seconds); unfit curve ⇒ r(2) = 1/2 ⇒ solo = 128;
  // Δout 128 = 2×64 tokens ⇒ R = ln1.4²/2.
  REQUIRE(want.scoreboard(128, 2000.0, 1.0, z, var, solo));
  CHECK_EQ(solo, 128.0);  // the per-slot inversion, pinned numerically
  CHECK_EQ(var, kR / 2.0);
  kal.fuse(z, var, 10.0, at(6.0));
  m.observe_scoreboard("solo", 128, 2000.0, at(6.0));
  double v = 0.0, sig = 0.0;
  REQUIRE(rate(m, "solo", 1, at(6.0), v, sig));
  CHECK_EQ(v, std::exp(kal.mu));  // EXACT — k̄, inversion, weighting all agree
  CHECK_EQ(sig, std::sqrt(kal.projected_s2(at(6.0))));

  // Idempotent redelivery (same totals again) moves nothing: no fuse, the
  // posterior ages only.
  const double mu_before = kal.mu;
  CHECK_FALSE(want.scoreboard(128, 2000.0, 1.0, z, var, solo));
  m.observe_scoreboard("solo", 128, 2000.0, at(7.0));
  REQUIRE(rate(m, "solo", 1, at(7.0), v, sig));
  CHECK_EQ(v, std::exp(mu_before));  // level untouched by a still read
}

TEST(o2_restart_resets_the_baseline_never_goes_negative) {
  PerfModel m{on_cfg()};
  m.set_measured_hint("solo", 10.0, "", 1);
  // One activity feed drives BOTH sides (a shared helper: an unobserved idle
  // stretch would honestly dilute k̄ toward 0 on both, never just one).
  O2Mirror want;
  auto act = [&](int a, double t) {
    m.observe_activity("solo", a, at(t));
    want.activity(a, at(t));
  };
  // Baseline read FIRST (a first sight only baselines), then the gauge.
  double z = 0.0, var = 0.0, solo = 0.0;
  CHECK_FALSE(want.scoreboard(128, 2000.0, 1.0, z, var, solo));
  m.observe_scoreboard("solo", 128, 2000.0, t0);
  act(2, 0.0);
  act(2, 4.0);  // k̄ over the window = 2
  double v = 0.0, sig = 0.0;
  CHECK_FALSE(rate(m, "solo", 1, t0, v, sig));  // baseline: nothing fused yet

  // llama-server restarts and the counters DROP: baseline reset, NO sample —
  // in particular no huge negative observation, and mu is never even seeded.
  CHECK_FALSE(want.scoreboard(5, 100.0, 1.0, z, var, solo));
  m.observe_scoreboard("solo", 5, 100.0, at(6.0));
  CHECK_FALSE(rate(m, "solo", 1, at(6.0), v, sig));  // still NOTHING fused

  // Then it decodes again against the NEW baseline: 123 tokens over 1900 ms
  // PER SLOT at k̄ = 2 ⇒ solo = (123/1.9) ÷ 0.5 — the FIRST observation, so
  // the prior seeds here.
  act(2, 8.0);  // the window re-covers at 2 (the reset zeroed the integrator)
  REQUIRE(want.scoreboard(5 + 123, 100.0 + 1900.0, 1.0, z, var, solo));
  CHECK_EQ(solo, (123.0 / 1.9) / 0.5);
  CHECK_EQ(var, kR / (123.0 / 64.0));  // mass credit is continuous (÷Δout/64)
  Kal kal;
  kal.fuse(z, var, 10.0, at(9.0));
  m.observe_scoreboard("solo", 5 + 123, 100.0 + 1900.0, at(9.0));
  double v3 = 0.0;
  REQUIRE(rate(m, "solo", 1, at(9.0), v3, sig));
  CHECK_EQ(v3, std::exp(kal.mu));  // EXACT through the restart
}

TEST(o2_discards_when_no_attribution_and_weights_by_token_mass) {
  // No-attribution discard: tokens moved while the gauge never saw activity
  // (integrator empty ⇒ fallback reads the instantaneous 0) — DISCARD, the k
  // is unobserved, and guessing one is how a poisoned belief gets born.
  PerfModel ghost{on_cfg()};
  ghost.set_measured_hint("solo", 10.0, "", 1);
  ghost.observe_activity("solo", 0, t0);
  ghost.observe_scoreboard("solo", 0, 0.0, at(1.0));      // baseline
  ghost.observe_scoreboard("solo", 128, 2000.0, at(6.0));  // tokens "moved"
  double v = 0.0, sig = 0.0;
  CHECK_FALSE(rate(ghost, "solo", 1, at(6.0), v, sig));  // discarded: silent

  // Token-mass weighting: 64 tokens/4 s and 6400 tokens/400 s at the SAME
  // rate (16 tok/s per slot, unfit r(1) = 1) differ 100× in observation
  // variance — the second pins the belief far harder, both the mean AND σ
  // checked EXACT against the replay.
  PerfModel m{on_cfg()};
  m.set_measured_hint("solo", 10.0, "", 1);
  m.observe_scoreboard("solo", 0, 0.0, at(2.0));  // baseline first
  m.observe_activity("solo", 1, at(1.0));
  m.observe_activity("solo", 1, at(10.0));
  m.observe_activity("solo", 1, at(15.0));  // every window slice at 1 ⇒ k̄ = 1
  m.observe_scoreboard("solo", 64, 4000.0, at(16.0));
  Kal kal;
  kal.fuse(std::log(16.0), kR, 10.0, at(16.0));  // 64 tokens ⇒ R = kR/1
  double v1 = 0.0, s1 = 0.0;
  REQUIRE(rate(m, "solo", 1, at(16.0), v1, s1));
  CHECK_EQ(v1, std::exp(kal.mu));
  CHECK_EQ(s1, std::sqrt(kal.projected_s2(at(16.0))));
  m.observe_activity("solo", 1, at(20.0));
  m.observe_activity("solo", 1, at(25.0));  // k̄ still 1
  m.observe_scoreboard("solo", 64 + 6400, 4000.0 + 400000.0, at(26.0));
  kal.fuse(std::log(16.0), kR / 100.0, 10.0, at(26.0));  // 100× the mass
  double v2 = 0.0, s2 = 0.0;
  REQUIRE(rate(m, "solo", 1, at(26.0), v2, s2));
  CHECK_EQ(v2, std::exp(kal.mu));  // the mass-pinned posterior, EXACT
  CHECK_EQ(s2, std::sqrt(kal.projected_s2(at(26.0))));
  CHECK(s2 < s1);                         // σ shrank with the token mass
}

TEST(kbar_is_the_time_weighted_mean_not_the_last_gauge) {
  // Tokens moved during a burst the gauge watched at active = 1; by read
  // time the gauge has dropped to 0. The naive "last gauge value" fallback
  // DISCARDS the sample; the INTEGRATOR knows k̄ = 1 and fuses it. Decisive
  // between the two implementations.
  PerfModel m{on_cfg()};
  m.set_measured_hint("solo", 10.0, "", 1);
  m.observe_scoreboard("solo", 0, 0.0, t0);      // baseline first
  for (int i = 0; i < 5; ++i) m.observe_activity("solo", 1, at(1.0 * i));
  m.observe_activity("solo", 0, at(5.0));        // [4,5) at 1 ⇒ k̄ = 1
  m.observe_scoreboard("solo", 64, 1000.0, at(5.5));  // 64 tok/s ÷ r(1) = 64
  double v = 0.0, sig = 0.0;
  REQUIRE(rate(m, "solo", 1, at(5.5), v, sig));  // fused despite a 0 gauge

  Kal kal;
  kal.fuse(std::log(64.0), kR, 10.0, at(5.5));
  CHECK_EQ(v, std::exp(kal.mu));  // EXACT
}

TEST(curve_fit_recovers_flat_and_extrapolates_past_the_knot) {
  PerfModel m{on_cfg()};
  m.set_measured_hint("flat", 10.0, "", 2);  // knot at slots=2
  // mockllama `--load-curve flat` truth: 40 tok/s at every k. Hot bins
  // (min_samples 20) at k=1..3 give two left points and one right point.
  for (int k = 1; k <= 3; ++k)
    for (int i = 0; i < 25; ++i)
      m.ingest("flat", decode_ks(40.0, 100, k, k), at(0.1 * static_cast<double>(k * 100 + i)));
  // Phase 2 — steady state at realistic spacing. The warm-up's k=2 samples
  // fused through the UNFITTED 1/k inversion while the truth is flat, which
  // biases them (that inversion pays (ln 2)² of variance, not unbiasedness);
  // once the fit locks (z = ln 40 exactly ever after), the posterior must
  // re-converge onto the truth. 1 s spacing keeps σ at its honest steady
  // state instead of the pathological 0.1 s one.
  for (int i = 0; i < 150; ++i) {
    const int k = 1 + (i % 3);
    m.ingest("flat", decode_ks(40.0, 100, k, k), at(40.0 + static_cast<double>(i)));
  }
  double v = 0.0, sig = 0.0;
  REQUIRE(rate(m, "flat", 4, at(200.0), v, sig));  // k=4: BEYOND the knot
  // Identical tps at every k ⇒ zero log-log slope ⇒ α1 = α2 = 0 exactly, so
  // r(4) = 1 and the answer is the converged level (~40) unscaled.
  CHECK(fabs(v - 40.0) < 40.0 * 0.02);
  const json::Value snap = m.snapshot_json(at(200.0));
  const json::Value& cu = snap.at("backends").at("flat").at("measured").at("curve");
  CHECK_EQ(cu.at("alpha1").as_double(), 0.0);
  CHECK_EQ(cu.at("alpha2").as_double(), 0.0);
  CHECK_TRUE(cu.at("fitted").as_bool());
}

TEST(curve_fit_recovers_reciprocal_and_extrapolates) {
  PerfModel m{on_cfg()};
  m.set_measured_hint("rec", 40.0, "", 2);
  // `--load-curve reciprocal` truth: tps(k) = 40/k — α1 ≈ 1 and k=4 (knot 2)
  // must predict ≈ 40/4 = 10 through the α2 continuation, extrapolating past
  // every measured bin.
  for (int k = 1; k <= 3; ++k) {
    const double tps = 40.0 / static_cast<double>(k);
    for (int i = 0; i < 25; ++i)
      m.ingest("rec", decode_ks(tps, 100, k, k), at(0.1 * static_cast<double>(k * 100 + i)));
  }
  const json::Value snap = m.snapshot_json(at(40.0));
  const json::Value& cu = snap.at("backends").at("rec").at("measured").at("curve");
  CHECK(fabs(cu.at("alpha1").as_double() - 1.0) < 0.05);  // EWMA lag makes it
  CHECK(fabs(cu.at("alpha2").as_double() - 1.0) < 0.05);  // near, not exactly
  CHECK_TRUE(cu.at("fitted").as_bool());
  double v = 0.0, sig = 0.0;
  REQUIRE(rate(m, "rec", 4, at(40.0), v, sig));
  CHECK(fabs(v - 10.0) < 10.0 * 0.05);
}

TEST(classes_pool_the_shape_and_level_priors_only_when_told) {
  PerfModel m{on_cfg()};
  // A: reciprocal truth (40, 20) with hot bins → the class fit's shape.
  m.set_measured_hint("a", 10.0, "", 2);
  m.set_measured_class("a", "c", false);
  // B: barely measured (one k=1 sample at 8) — too few hot bins alone, but
  // A's fit is B's curve. Its level lands on the hint-prior pull (8^0.81).
  m.set_measured_hint("b", 1.0, "", 2);
  m.set_measured_class("b", "c", false);
  // E: newcomer, hint 1, class member WITH pool_level → prior = class mean.
  m.set_measured_hint("e", 1.0, "", 2);
  m.set_measured_class("e", "c", true);
  // E2: identical but NOT classed: hint prior. E3: classed WITHOUT pool_level:
  // also hint prior (shape pools, level never leaks without pool_level).
  m.set_measured_hint("e2", 1.0, "", 2);
  m.set_measured_hint("e3", 1.0, "", 2);
  m.set_measured_class("e3", "c", false);

  for (int i = 0; i < 25; ++i) m.ingest("a", decode_ks(40.0, 100, 1, 1), at(0.1 * i));
  for (int i = 0; i < 25; ++i) m.ingest("a", decode_ks(20.0, 100, 2, 2), at(10.0 + 0.1 * i));
  m.ingest("b", decode_ks(8.0, 100, 1, 1), at(20.0));
  for (const char* n : {"e", "e2", "e3"}) m.ingest(n, decode_ks(8.0, 100, 1, 1), at(21.0));

  const double gain = kP / (kP + kR);  // first-sample Kalman gain (exact)
  const double hint_level = std::exp(gain * std::log(8.0));  // 1^(1-g) · 8^g

  double v = 0.0, sig = 0.0;
  // B inherits the class shape: k=2 is r ≈ 2^-1 = 0.5 of B's own level. The
  // fit carries the bins' EWMA lag, so 5% (A's own k-ratio carries the same
  // lag, and B's level is exact): the SHAPE is what pooled.
  REQUIRE(rate(m, "b", 2, at(21.0), v, sig));
  CHECK(fabs(v - hint_level * 0.5) < hint_level * 0.05);
  const json::Value snap = m.snapshot_json(at(21.0));
  CHECK_TRUE(snap.at("backends").at("b").at("measured").at("curve").at("fitted").as_bool());
  // E3 (shape-only class) keeps the hint prior; E2 (no class) identical —
  // EXACT (one pull from the same prior); E (pool_level) is pulled toward the
  // class level mean instead — strictly higher than the hint prior, but not
  // to A's 40.
  double ve = 0.0, ve2 = 0.0, ve3 = 0.0;
  REQUIRE(rate(m, "e", 1, at(21.0), ve, sig));
  REQUIRE(rate(m, "e2", 1, at(21.0), ve2, sig));
  REQUIRE(rate(m, "e3", 1, at(21.0), ve3, sig));
  CHECK_EQ(ve2, hint_level);  // EXACT (both hint prior, one pull)
  CHECK_EQ(ve3, hint_level);  // EXACT (classes pool SHAPE, not level)
  CHECK(ve > hint_level * 1.2);  // the class mean pulled it up…
  CHECK(ve < 40.0);              // …toward the mean, not to A's level
}

TEST(o2_reaches_below_the_noise_gate) {
  PerfModel m{on_cfg()};
  PerfModel blind{on_cfg()};
  m.set_measured_hint("solo", 10.0, "", 1);
  blind.set_measured_hint("solo", 10.0, "", 1);
  const double kSlotMs = 5.0 / 16.0 * 1000.0;  // 5 tokens at 16 tok/s: 312.5
                                               // PER-SLOT ms each batch
  for (int i = 0; i < 40; ++i) {
    // 5 completion tokens: below min_stream_tokens (20) — NEVER binned, the
    // O1 path never sees them; the vendor counters still accrue.
    m.ingest("solo", decode_ks(16.0, 5, 1, 1), at(1.0 * i));
    blind.ingest("solo", decode_ks(16.0, 5, 1, 1), at(1.0 * i));
    m.observe_activity("solo", 1, at(1.0 * i));
    blind.observe_activity("solo", 1, at(1.0 * i));
    m.observe_scoreboard("solo", 5 * (i + 1), kSlotMs * (i + 1), at(1.0 * i));
  }
  double v = 0.0, sig = 0.0;
  CHECK_FALSE(m.tps_at("solo", 1, v));  // the bins stayed cold — by doctrine
  REQUIRE(rate(m, "solo", 1, at(40.0), v, sig));  // the posterior KNOWS anyway
  CHECK(fabs(v - 16.0) < 16.0 * 0.1);             // ≈ the true per-slot rate
  double vb = 0.0;
  CHECK_FALSE(rate(blind, "solo", 1, at(40.0), vb, sig));  // …O1-only stays mute
}

TEST(snapshot_roundtrip_and_absence_tolerance) {
  PerfModel m{on_cfg()};
  m.set_measured_hint("solo", 10.0, "c", 2);
  for (int i = 0; i < 40; ++i) m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(1.0 * i));
  for (int i = 0; i < 25; ++i) m.ingest("solo", decode_ks(20.0, 100, 2, 2), at(50.0 + 1.0 * i));
  const util::TimePoint now = at(80.0);
  const json::Value snap = m.snapshot_json(now);
  const json::Value& md = snap.at("backends").at("solo").at("measured");
  CHECK(fabs(md.at("level_tps").as_double() - 40.0) < 0.5);
  CHECK(md.at("sigma_log").as_double() > 0.0);
  CHECK(md.at("n_eff").as_double() >= 5.0);
  CHECK_TRUE(md.at("trusted").as_bool());
  CHECK_TRUE(md.at("curve").at("fitted").as_bool());

  // Round-trip into a FRESH model (the M6b contract) — same clock, and with
  // the hint wired AFTER the load to pin order-independence.
  PerfModel m2{on_cfg()};
  CHECK_TRUE(m2.load_json(snap, now, util::Duration(7 * 24 * 3600 * 1000)));
  m2.set_measured_hint("solo", 999.0, "", 2);  // must NOT clobber the posterior
  double v1 = 0.0, v2 = 0.0, s1 = 0.0, s2v = 0.0;
  REQUIRE(rate(m, "solo", 1, now, v1, s1));
  REQUIRE(rate(m2, "solo", 1, now, v2, s2v));
  CHECK(fabs(v2 - v1) < v1 * 0.02);  // round2(2 decimals) is the only loss
  CHECK(fabs(s2v - s1) < 0.02);

  // Absent-key tolerance: a pre-M7 file (the `measured` object stripped from
  // the wire format) loads unchanged and simply has no posterior to answer
  // with — the bins still load and serve the lower tiers exactly as before.
  std::string text = json::dump(snap);
  const size_t pos = text.find("\"measured\":");
  REQUIRE(pos != std::string::npos);
  size_t i = text.find('{', pos), depth = 0, end = i;
  for (; end < text.size(); ++end) {
    if (text[end] == '{') ++depth;
    else if (text[end] == '}' && --depth == 0) break;
  }
  std::string stripped = text.substr(0, pos - 1) + text.substr(end + 1);
  // (the -1 removes the comma the object's predecessor left behind)
  auto parsed = json::parse(stripped);
  auto* pv = std::get_if<json::Value>(&parsed);
  REQUIRE(pv != nullptr);
  PerfModel m3{on_cfg()};
  CHECK_TRUE(m3.load_json(*pv, now, util::Duration(7 * 24 * 3600 * 1000)));
  double v3 = 0.0, s3 = 0.0;
  CHECK_FALSE(m3.measured_rate("solo", 1, now, v3, s3));  // no posterior: silent
  double vb3 = 0.0;
  CHECK_TRUE(m3.tps_at("solo", 1, vb3));  // the M6 half loaded intact
  CHECK(fabs(vb3 - 40.0) < 0.5);
}

TEST_MAIN()

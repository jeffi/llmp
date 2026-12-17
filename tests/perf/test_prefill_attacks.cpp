// perf.md §6 test_prefill_attacks — the INDEPENDENT adversarial pass over
// the #41 prefill fit (QA lane, decision #41 wave 2). Where test_prefill.cpp
// pins the fit the author chose, this file tries to break it: clocks and
// discounts an operator can actually configure, a state document that lies
// (every statistic corrupted individually and combined), denormals and
// overflow shapes at the ingest guard, backwards clocks, cancellation dust
// in den, sample spam, and single-turn leverage. Findings that turned into
// fixes are pinned at the top with the measured pre-fix number in the
// comment; findings that are tradeoffs are pinned exactly as OBSERVED —
// never an idealised one.
#include <llmp/test/test.hpp>

#include <llmp/perf/perf.hpp>
#include <llmp/json/json.hpp>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

using namespace llmp;
using namespace llmp::perf;

namespace {

// A CHECK that names which corruption case failed (the battery walks a
// table; the file:line alone would not say which row). The testkit macros
// above are the pattern; this one adds the case label.
#define CHECK_MSG(expr, msg)                                              \
  do {                                                                    \
    if (!(expr))                                                          \
      ::llmp::test::report(__FILE__, __LINE__,                            \
                           std::string("CHECK(" #expr "): ") + (msg));    \
  } while (0)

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

// ---- state-document fabrication ------------------------------------------------
// One backend, one prefill area carrying samples/tps/hot (so the row loads)
// plus the #41 fit keys as (value, type). KeyType::Null means the key is
// ABSENT; Str renders the number as a string. The json PARSER rejects NaN
// and Infinity tokens, so the Value-level cases stand in for a state file
// crafted by hand (or a future writer): the load seam must hold either way.
enum class KeyType { Null, Num, Str, Bool };
using FitKey = std::pair<const char*, std::pair<double, KeyType>>;

json::Value make_doc(double age_s, const std::vector<FitKey>& fit) {
  json::Value be = json::Value::object();
  be["age_s"] = json::Value(age_s);
  json::Value pf = json::Value::object();
  pf["samples"] = json::Value(int64_t{80});
  pf["tps"] = json::Value(400.0);
  pf["hot"] = json::Value(true);
  for (const auto& [key, spec] : fit) {
    switch (spec.second) {
      case KeyType::Num: pf[key] = json::Value(spec.first); break;
      case KeyType::Str:
        pf[key] = json::Value(std::to_string(static_cast<int64_t>(spec.first)));
        break;
      case KeyType::Bool: pf[key] = json::Value(true); break;
      case KeyType::Null: break;  // absent
    }
  }
  be["prefill"] = std::move(pf);
  json::Value bes = json::Value::object();
  bes["s"] = std::move(be);
  json::Value doc = json::Value::object();
  doc["backends"] = std::move(bes);
  return doc;
}

// The five keys of a sound fitted document: y = 400 ms + 0.5 ms/token·x at
// n = 80 — the test_prefill persistence truth, exact in binary (fitted at
// the derived 40, floor at 80, and the document sits exactly on both).
const std::vector<FitKey> kGoodFit = {
    {"n", {80.0, KeyType::Num}},     {"sx", {48000.0, KeyType::Num}},
    {"sy", {56000.0, KeyType::Num}}, {"sxx", {4.16e7, KeyType::Num}},
    {"sxy", {4.0e7, KeyType::Num}}};

std::vector<FitKey> fit_with(const char* bad_key, double bad,
                             KeyType type = KeyType::Num) {
  std::vector<FitKey> fit;
  for (const auto& kv : kGoodFit)
    fit.emplace_back(kv.first, std::strcmp(kv.first, bad_key) == 0
                                   ? std::pair<double, KeyType>{bad, type}
                                   : kv.second);
  return fit;
}

double rendered(PerfModel& m, const char* key, double def = -7.0) {
  return m.snapshot_json(at(100.0))
      .at("backends")
      .at("s")
      .at("prefill")
      .at(key)
      .as_double(def);
}

const double kNaN = std::numeric_limits<double>::quiet_NaN();
const double kInf = std::numeric_limits<double>::infinity();

}  // namespace

// ---------------------------------------------------------------------------
// THE LOAD-PATH FIX, pinned (shipped with this file's first commit):
// load_json discounted rows and fit sums by pow(0.5, age/half_life_s)
// WITHOUT guarding the divisor. The CLI reaches half_life_s == 0
// (`--tune-half-life 0` — validate() admits "must be >= 0 or 'inf'") and
// half_life_s == -0.001 (`--tune-half-life inf`: the indefinite() -1 ms
// sentinel arrives as ms/1000). Measured BEFORE the fix, real documents,
// ASan preset:
//   age 0 + half-life 0  → 0/0 = NaN discount: UBSan float-divide-by-zero
//     (perf.cpp:1005/1011) and float-cast-overflow (rows cast NaN→uint64,
//     perf.cpp:991); the fit sums adopted NaN and the estimator went
//     PERMANENTLY mute — n rendered NaN and 300 fresh feeds never woke it.
//   age 0.5 s + half-life -0.001 → discount 2^500: a 3-sample document
//     loaded with n = 9.82e150, fitted=TRUE, floor 0.4 s ANSWERING — the
//     rate and floor gates (40/80) walked open on fabricated confidence.
// The fix clamps the discount to the live path's own discipline (alpha_for,
// feed_fit_locked): a non-positive half-life is memoryless, so a load
// adopts NOTHING — discount 0 means exactly what alpha 1 means live.
TEST(tune_half_life_zero_and_infinite_cannot_fabricate_or_poison_a_fit) {
  PerfModel src{on_cfg()};
  for (int i = 0; i < 80; ++i)
    src.ingest("s", sample_of(i % 2 ? 1000 : 200, i % 2 ? 900.0 : 500.0), at(100.0));
  double v = 0.0, f = 0.0;
  REQUIRE(src.prefill_tps("s", v));
  REQUIRE(src.prefill_floor("s", f));

  // ---- '--tune-half-life 0' + a document whose age_s is 0 (busy fleet: a
  // snapshot taken in the same ms as the last completion). Post-fix the
  // memoryless load adopts NOTHING (discount 0) — never NaN.
  const json::Value snap0 = src.snapshot_json(at(100.0));  // age_s 0.0
  PerfModel::Config zero = on_cfg();
  zero.half_life_s = 0.0;
  {
    PerfModel m{zero};
    CHECK_TRUE(m.load_json(snap0, at(100.0), util::Duration(86400 * 1000)));
    CHECK_FALSE(m.prefill_tps("s", v));       // no fit adopted, no fallback
    CHECK_FALSE(m.prefill_floor("s", f));
    CHECK_EQ(rendered(m, "n"), 0.0);          // NOT NaN: nothing was adopted
    // Memoryless is memoryless: every live sample rides alone (w = 0), so
    // n stays EXACTLY 1 and the fit gate can never open — the model is
    // inert, which is the live path's own contract for half-life 0. The
    // fix's signature is that it is inert NOT POISONED: pre-fix n stuck at
    // NaN and the sums died with it; post-fix the state stays finite and
    // the estimator would re-learn the instant a real half-life returned.
    for (int i = 0; i < 400; ++i)
      m.ingest("s", sample_of(i % 2 ? 1000 : 200, i % 2 ? 900.0 : 500.0),
               at(101.0 + static_cast<double>(i)));
    CHECK_EQ(rendered(m, "n"), 1.0);          // finite, never NaN
    CHECK_FALSE(m.prefill_tps("s", v));       // honest denial, not a mute
    CHECK_FALSE(m.prefill_floor("s", f));
  }

  // ---- '--tune-half-life inf' (-1 ms sentinel ⇒ -0.001 s) + aged docs:
  // discount 2^500 at age 0.5 s, +inf at age 600 s. Post-fix both adopt
  // nothing; pre-fix one FABRICATED a fit and the other poisoned to inf.
  const json::Value snap_half = src.snapshot_json(at(100.5));  // age_s 0.5
  const json::Value snap_old = src.snapshot_json(at(700.0));   // age_s 600
  PerfModel::Config neg = on_cfg();
  neg.half_life_s = -0.001;
  for (const json::Value& doc : {snap_half, snap_old}) {
    PerfModel m{neg};
    CHECK_TRUE(m.load_json(doc, at(700.0), util::Duration(86400 * 1000)));
    CHECK_EQ(m.snapshot_json(at(700.0))
                 .at("backends")
                 .at("s")
                 .at("prefill")
                 .at("n")
                 .as_double(-7.0),
             0.0);
    CHECK_FALSE(m.prefill_tps("s", v));  // an inflated n must not exist
    CHECK_FALSE(m.prefill_floor("s", f));
  }

  // Positive control: the clamp changed NOTHING for a real half-life — an
  // age-0 document still round-trips the whole fit, and a half-second-old
  // one still answers the rate with the age-invariant slope (the floor
  // gate, sitting exactly on n = 80, goes cold under ANY discount — the
  // behaviour test_prefill already pins).
  {
    PerfModel m{on_cfg()};
    CHECK_TRUE(m.load_json(snap0, at(100.0), util::Duration(86400 * 1000)));
    CHECK_TRUE(m.prefill_tps("s", v));
    CHECK_EQ(v, 2000.0);
    CHECK_TRUE(m.prefill_floor("s", f));
    CHECK_EQ(f, 0.4);
    PerfModel m_old{on_cfg()};
    CHECK_TRUE(m_old.load_json(snap_half, at(100.5), util::Duration(86400 * 1000)));
    CHECK_TRUE(m_old.prefill_tps("s", v));  // n ≈ 79.95 ≥ 40: rate warm
    // slope age-invariant — at 1e-12, not bit-exact: 0.5^(0.5/600) is not
    // a power of two, so each of the five sums takes its own rounding
    // (test_prefill's bit-identity holds at age = one half-life, d = 0.5).
    CHECK(fabs(v - 2000.0) < 2000.0 * 1e-12);
  }
}

// ---------------------------------------------------------------------------
// The fit-key corruption battery. x, y > 0 by the ingest gate, so every
// statistic is ≥ 0 and finite BY CONSTRUCTION — a document claiming
// otherwise is corrupt and the seed adopts NOTHING (all five keys are
// all-or-nothing; one bad key voids the whole fit, never a partial adopt).
// The rows in the same document still load: the corruption is scoped.
TEST(corrupt_fit_sums_in_the_state_document_are_adopted_as_nothing) {
  struct Case {
    std::vector<FitKey> fit;
    const char* what;
  };
  const Case cases[] = {
      {fit_with("n", kNaN), "n=NaN"},
      {fit_with("sx", kNaN), "sx=NaN"},
      {fit_with("sy", kNaN), "sy=NaN"},
      {fit_with("sxx", kNaN), "sxx=NaN"},
      {fit_with("sxy", kNaN), "sxy=NaN"},
      {fit_with("sxy", kInf), "sxy=+inf"},
      {fit_with("n", -kInf), "n=-inf"},
      {fit_with("sxx", -1.0), "sxx<0"},
      {fit_with("n", -5.0), "n<0"},
      {fit_with("sx", -0.5), "sx<0"},
      {fit_with("sxy", -1e300), "sxy huge negative"},
      {fit_with("sxx", 4.16e7, KeyType::Str), "sxx typed as a string"},
      {fit_with("n", 80.0, KeyType::Bool), "n typed as true"},
      {fit_with("sxy", 4.0e7, KeyType::Null), "sxy key absent"},
      {fit_with("n", 80.0, KeyType::Null), "n key absent"},
      // Combined: every sum NaN at once, and the sound-but-absurd twin
      // where the five sums are individually finite ≥ 0.
      {{{"n", {kNaN, KeyType::Num}},
        {"sx", {kNaN, KeyType::Num}},
        {"sy", {kNaN, KeyType::Num}},
        {"sxx", {kNaN, KeyType::Num}},
        {"sxy", {kNaN, KeyType::Num}}},
       "all five NaN"},
  };
  double v = 0.0, f = 0.0;
  for (const Case& c : cases) {
    PerfModel m{on_cfg()};
    const json::Value doc = make_doc(0.0, c.fit);
    CHECK_MSG(m.load_json(doc, at(100.0), util::Duration(86400 * 1000)),
              std::string("the rows beside a corrupt fit must still load: ") +
                  c.what);
    CHECK_EQ_MSG(rendered(m, "n"), 0.0, c.what);  // adopted NOTHING
    CHECK_MSG(!m.prefill_tps("s", v), c.what);
    CHECK_MSG(!m.prefill_floor("s", f), c.what);
    CHECK_MSG(!m.snapshot_json(at(100.0))
                   .at("backends")
                   .at("s")
                   .at("prefill")
                   .at("fitted")
                   .as_bool(true),
              c.what);
    // the row the fit shares its object with survived (no collateral):
    CHECK_EQ_MSG(rendered(m, "tps"), 400.0, c.what);
  }
}

// A document may be SOUND (finite, ≥ 0) and still encode a fit the derive
// must deny: sums whose line has a NEGATIVE intercept or NEGATIVE slope may
// not become trusted at load — the doc cannot fabricate `fitted`, only
// statistics that RE-derive to a denial. (The negative-intercept sums are
// exactly what a snapshot of a denied live fit would have written — the
// round trip must stay a denial, per test_prefill's §4.1 pin.)
TEST(sums_encoding_an_impossible_line_load_but_never_become_trusted) {
  double v = 0.0, f = 0.0;
  {  // intercept = -500 ms, slope = 1.0 (the (1000,500)×3,(2000,1500)×3 fit):
     // n = 6, sx = 9000, sy = 6000, sxx = 1.5e7, sxy = 1.05e7.
    PerfModel m{on_cfg(2)};  // fit gate 4, floor gate 8: the n gate is OPEN
    const json::Value doc = make_doc(0.0, {
        {"n", {6.0, KeyType::Num}}, {"sx", {9000.0, KeyType::Num}},
        {"sy", {6000.0, KeyType::Num}}, {"sxx", {1.5e7, KeyType::Num}},
        {"sxy", {1.05e7, KeyType::Num}}});
    CHECK_TRUE(m.load_json(doc, at(100.0), util::Duration(86400 * 1000)));
    CHECK_EQ(rendered(m, "n"), 6.0);   // the statistics ARE adopted (sound)…
    CHECK_FALSE(m.prefill_tps("s", v));  // …but derive denies: no rate,
    CHECK_FALSE(m.prefill_floor("s", f));  // no negative floor charged
    const json::Value pre = m.snapshot_json(at(100.0))
                                .at("backends")
                                .at("s")
                                .at("prefill");
    CHECK_FALSE(pre.at("fitted").as_bool(true));
    CHECK_EQ(pre.at("floor_ms").as_double(-1.0), 0.0);  // never rendered < 0
  }
  {  // NEGATIVE slope: y = 1000 − 0.1x at x ∈ {100, 1000} (two x values, so
     // den clears the dust floor and the DENIAL is the slope's, not the
     // spread's): n = 40, sx = 22000, sy = 38000, sxx = 2.02e7, sxy = 1.78e7.
    PerfModel m{on_cfg(2)};
    const json::Value doc = make_doc(0.0, {
        {"n", {40.0, KeyType::Num}}, {"sx", {22000.0, KeyType::Num}},
        {"sy", {38000.0, KeyType::Num}}, {"sxx", {2.02e7, KeyType::Num}},
        {"sxy", {1.78e7, KeyType::Num}}});
    CHECK_TRUE(m.load_json(doc, at(100.0), util::Duration(86400 * 1000)));
    CHECK_EQ(rendered(m, "n"), 40.0);
    CHECK_FALSE(m.prefill_tps("s", v));    // slope < 0 never answers
    CHECK_FALSE(m.prefill_floor("s", f));  // and never from a doc either
  }
}

// ---------------------------------------------------------------------------
// SOUND-but-absurd sums (every key finite, ≥ 0 — nothing the load seam can
// call corrupt) must still never answer, and the OBSERVED consequence is
// pinned as the tradeoff it is: a hand-written document mutes that
// backend's prefill reads until its own decay retires the sums (~1030
// half-lives for 1e308 at the default half-life). The reads are honestly
// false — the caller owns the fallback — so this is not a wrong number,
// but it IS a fact about who trusts the state file.
TEST(sound_but_absurd_sums_answer_false_and_mute_until_their_own_decay) {
  double v = 0.0, f = 0.0;
  PerfModel m{on_cfg()};
  const json::Value doc = make_doc(0.0, {
      {"n", {1e308, KeyType::Num}}, {"sx", {1e308, KeyType::Num}},
      {"sy", {1e308, KeyType::Num}}, {"sxx", {1e308, KeyType::Num}},
      {"sxy", {1e308, KeyType::Num}}});
  CHECK_TRUE(m.load_json(doc, at(100.0), util::Duration(86400 * 1000)));
  CHECK_FALSE(m.prefill_tps("s", v));   // den = inf − inf / inf > inf: denied
  CHECK_FALSE(m.prefill_floor("s", f));
  CHECK_FALSE(m.snapshot_json(at(100.0))
               .at("backends")
               .at("s")
               .at("prefill")
               .at("fitted")
               .as_bool(true));
  // The 200 honest turns that follow are absorbed by the 1e308 mass: the
  // reads stay FALSE (never a wrong number), and that is the whole extent
  // of the damage — pinned so the mute is a known, bounded-by-decay fact.
  for (int i = 0; i < 200; ++i)
    m.ingest("s", sample_of(i % 2 ? 1000 : 200, i % 2 ? 900.0 : 500.0),
             at(101.0 + static_cast<double>(i)));
  CHECK_FALSE(m.prefill_tps("s", v));
  CHECK_FALSE(m.prefill_floor("s", f));
}

// The M6b interop contract, adversarially: a pre-#41 document (no fit keys
// at all) must not let a measured model FABRICATE a fit from the ratio row,
// and a document that CARRIES fit keys must be ignored BYTE-IDENTICALLY by
// the lower tier — the same reader, two documents, one dump.
TEST(the_lower_tier_ignores_fit_keys_byte_identically) {
  double v = 0.0, f = 0.0;
  const json::Value doc_with = make_doc(0.0, kGoodFit);
  const json::Value doc_without = make_doc(0.0, {});
  {
    PerfModel off1;  // measured = false: the pre-#41 reader
    PerfModel off2;
    CHECK_TRUE(off1.load_json(doc_with, at(100.0), util::Duration(86400 * 1000)));
    CHECK_TRUE(off2.load_json(doc_without, at(100.0), util::Duration(86400 * 1000)));
    CHECK_EQ(json::dump(off1.snapshot_json(at(100.0))),
             json::dump(off2.snapshot_json(at(100.0))));  // silent in both
    CHECK_TRUE(off1.prefill_tps("s", v));                 // the ratio row rode on
    CHECK_EQ(v, 400.0);
    CHECK_FALSE(off1.prefill_floor("s", f));
    // and re-saving through the lower tier DROPS the fit keys (the freeze
    // is a property of the writer too — a measured→off→measured restart
    // loses the fit; pinned here because the interop sentence gets quoted).
    const std::string out = json::dump(off1.snapshot_json(at(100.0)));
    CHECK_TRUE(out.find("floor_ms") == std::string::npos);
    CHECK_TRUE(out.find("\"sxy\"") == std::string::npos);
  }
  {  // the measured reader with no fit keys at all: no fit, NO ratio fallback
    PerfModel on{on_cfg()};
    CHECK_TRUE(on.load_json(doc_without, at(100.0), util::Duration(86400 * 1000)));
    CHECK_FALSE(on.prefill_tps("s", v));
    CHECK_FALSE(on.prefill_floor("s", f));
    CHECK_EQ(rendered(on, "n"), 0.0);
    CHECK_EQ(rendered(on, "tps"), 400.0);  // the row still seeded
  }
  // A NEGATIVE age (document dated in the future — clock jump between save
  // and boot) must reject the whole backend entry, never inflate it.
  {
    PerfModel m{on_cfg()};
    const json::Value future = make_doc(-1.0, kGoodFit);
    CHECK_FALSE(m.load_json(future, at(100.0), util::Duration(86400 * 1000)));
    CHECK_FALSE(m.prefill_tps("s", v));
    CHECK_FALSE(m.prefill_floor("s", f));
  }
}

// ---------------------------------------------------------------------------
// The ingest guard, attacked at the denormal and overflow ends of the real
// line: prompt_ms values whose /1000 underflows may reach NEITHER the ratio
// nor the fit (the sec > 0.0 gate is shared); values whose products overflow
// must be rejected WITHOUT COUNTING — not even the decay clock may move.
// The positive half is the poison-resistance claim: a hot fit bombarded with
// ten INT64_MAX/1e292 turns (x·y = +inf), ten with prompt_ms = +inf and a
// NaN turn answers bit-identically to never having met them, and the very
// next half-life still measures from the LAST GOOD feed, not from the noise.
TEST(denormal_and_overflow_traffic_cannot_reach_or_poison_a_fit) {
  // (a) underflow never enters: 5e-324 / 2.2e-323 / 1e-323 all give
  // sec = ms/1000 == 0.0 — the same gate that saves the ratio from a UBSan
  // float-divide-by-zero saves the regression (test_prefill (b) pins the
  // 1e-323 twin; this walks the ladder up to the exact DBL_MIN edge).
  PerfModel m{on_cfg(2)};
  for (int i = 0; i < 6; ++i)
    m.ingest("s", sample_of(1000, 5e-324), at(10.0 + static_cast<double>(i)));
  for (int i = 0; i < 6; ++i)
    m.ingest("s", sample_of(1000, 2.2e-323), at(20.0 + static_cast<double>(i)));
  for (int i = 0; i < 6; ++i)
    m.ingest("s", sample_of(1000, 1e-323), at(30.0 + static_cast<double>(i)));
  CHECK_EQ(rendered(m, "n"), 0.0);  // not one of them was even counted
  double v = 0.0, f = 0.0;
  CHECK_FALSE(m.prefill_tps("s", v));
  CHECK_FALSE(m.prefill_floor("s", f));

  // (b) sec > 0 with a denormal y DOES reach the fit (1e-320/1000 = 1e-323,
  // subnormal, nonzero) and the fit must still refuse to answer: with a
  // real x-spread the slope either underflows to 0 (slope > 0 denies) or
  // comes out so small that 1000/slope overflows (the rate guard denies).
  // Either way: counted, unfitted, finite — never a NaN state.
  PerfModel den{on_cfg(2)};  // gates 4/8: the n gate is open on purpose
  for (int i = 0; i < 10; ++i)
    den.ingest("s", sample_of(i % 2 ? 400000 : 100, 1e-320), at(40.0 + static_cast<double>(i)));
  CHECK_FALSE(den.prefill_tps("s", v));
  CHECK_FALSE(den.prefill_floor("s", f));
  CHECK(den.snapshot_json(at(50.0))
            .at("backends")
            .at("s")
            .at("prefill")
            .at("n")
            .as_double(-1.0) > 0.0);  // evidence counted…
  CHECK_FALSE(den.snapshot_json(at(50.0))
                  .at("backends")
                  .at("s")
                  .at("prefill")
                  .at("fitted")
                  .as_bool(true));  // …answered never

  // (c) x·y overflow on a HOT fit: rejected without counting it — and
  // without ADVANCING the decay clock, because feed_fit_locked commits
  // `last` only with the sums.
  PerfModel hot{on_cfg()};
  for (int i = 0; i < 100; ++i)
    hot.ingest("s", sample_of(i % 2 ? 1000 : 200, i % 2 ? 900.0 : 500.0), at(100.0));
  double v0 = 0.0, f0 = 0.0;
  REQUIRE(hot.prefill_tps("s", v0));
  REQUIRE(hot.prefill_floor("s", f0));
  const double n0 = rendered(hot, "n");
  for (int i = 0; i < 10; ++i)
    hot.ingest("s", sample_of(INT64_MAX, 1e292), at(200.0 + static_cast<double>(i)));
  for (int i = 0; i < 10; ++i)
    hot.ingest("s", sample_of(INT64_MAX, 1e308), at(220.0 + static_cast<double>(i)));
  for (int i = 0; i < 10; ++i)
    hot.ingest("s", sample_of(INT64_MAX, kInf), at(240.0 + static_cast<double>(i)));
  hot.ingest("s", sample_of(INT64_MAX, kNaN), at(250.0));
  double v1 = 0.0, f1 = 0.0;
  REQUIRE(hot.prefill_tps("s", v1));
  REQUIRE(hot.prefill_floor("s", f1));
  CHECK_EQ(v1, v0);  // BIT-identical: the bombardment touched nothing
  CHECK_EQ(f1, f0);
  CHECK_EQ(rendered(hot, "n"), n0);
  // The clock proof: at exactly one half-life past the LAST GOOD FEED
  // (t=100), the old mass keeps weight EXACTLY 0.5 — had any rejected
  // sample advanced `last` to t≈250, the halving would still be ahead.
  hot.ingest("s", sample_of(1000, 900.0), at(700.0));
  CHECK_EQ(rendered(hot, "n"), std::round((0.5 * n0 + 1.0) * 100.0) / 100.0);

  // (d) the legitimate monster: INT64_MAX tokens with a SANE ms — every
  // product finite, so the sums ACCEPT it and every derive gate passes on
  // its own terms (slope > 0, intercept ≈ 703 ms ≥ 0, all finite, den far
  // above the dust floor). OBSERVED: fitted=1 and the rate ANSWERS 4.7039
  // e19 tok/s — absurd (the truth here is 2000), because the discounted
  // line is dragged to the outlier's own y/x ratio; core would price
  // t_pre ≈ 0 off it, i.e. the pure UNDERCHARGE direction §step-0's
  // leverage note admits for a two-parameter fit. The floor read stays
  // honestly FALSE on its own n-gate (the monster is one sample of mass:
  // n = 51.94 < 80). No gate is violated, nothing is non-finite, and the
  // half-life decay retires the point — the same transient the leverage
  // case below pins at human scale. Pinned as OBSERVED: whether a monster
  // denies (negative intercept) or misanswers (positive one) is data-depen
  // dent; what must never happen is a broken number, and that is asserted.
  hot.ingest("s", sample_of(INT64_MAX, 900.0), at(701.0));
  REQUIRE(hot.prefill_tps("s", v));       // answers… absurdly… FINITELY:
  CHECK(v > 1e18 && v < 1e21);            // observed 4.7039e19
  CHECK(std::isfinite(v));
  CHECK_FALSE(hot.prefill_floor("s", f)); // n-gate holds the floor shut
  const json::Value pre =
      hot.snapshot_json(at(701.0)).at("backends").at("s").at("prefill");
  CHECK(std::isfinite(pre.at("sx").as_double(0.0)) &&
        std::isfinite(pre.at("sxx").as_double(0.0)) &&
        std::isfinite(pre.at("sxy").as_double(0.0)));
  CHECK_EQ(pre.at("n").as_double(0.0), 51.94);  // rendered: 51 honest-half
  CHECK(pre.at("fitted").as_bool(false));       // + the monster, honest n
}

// ---------------------------------------------------------------------------
// Clocks. steady_clock does not go backwards, but llmp restores `last` from
// a state file written under another boot, and ingest stamps the CLOCK OF
// COMPLETION — the seam must behave for dt < 0 (idempotent-redelivery
// discipline: no decay, sample still counts, `last` follows — Ewma's own
// rule) and for dt so large the weight underflows (memory reboots at n = 1,
// exactly as after a half-life of silence × ∞). The mirror replays the same
// IEEE-754 operations; the comparison is bit-identical on the rendered
// sums — the test_prefill doctrine, on a clock that misbehaves.
TEST(clock_attacks_backwards_freezes_and_millennia_reboot_the_fit) {
  struct Mirror {  // feed_fit_locked op-for-op, dt ≤ 0 ⇒ w stays 1.0
    double n = 0.0, sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
    util::TimePoint last{};
    void feed(double x, double y, util::TimePoint now) {
      double w = 1.0;
      if (n > 0.0) {
        const double dt = static_cast<double>(
                              std::chrono::duration_cast<util::Duration>(now - last)
                                  .count()) /
                          1000.0;
        if (dt > 0.0) w = std::pow(0.5, dt / 600.0);
      }
      const double n1 = n * w + 1.0, sx1 = sx * w + x, sy1 = sy * w + y;
      const double sxx1 = sxx * w + x * x, sxy1 = sxy * w + x * y;
      if (std::isfinite(n1) && std::isfinite(sx1) && std::isfinite(sy1) &&
          std::isfinite(sxx1) && std::isfinite(sxy1)) {
        n = n1; sx = sx1; sy = sy1; sxx = sxx1; sxy = sxy1; last = now;
      }
    }
  } mm;
  PerfModel m{on_cfg()};
  const double xs[2] = {200.0, 1000.0};
  const double ys[2] = {500.0, 900.0};
  for (int i = 0; i < 10; ++i) {  // warm… (one instant: n exact)
    m.ingest("s", sample_of((int64_t)xs[i % 2], ys[i % 2]), at(1000.0));
    mm.feed(xs[i % 2], ys[i % 2], at(1000.0));
  }
  for (int i = 0; i < 5; ++i) {  // …clock walks BACK 500 s…
    m.ingest("s", sample_of(400, 600.0), at(500.0));
    mm.feed(400.0, 600.0, at(500.0));
  }
  for (int i = 0; i < 5; ++i) {  // …and jumps past the old mark (dt from the
    m.ingest("s", sample_of(700, 750.0), at(1100.0));  // rewound `last`, not
    mm.feed(700.0, 750.0, at(1100.0));                 // from the past peak)
  }
  const json::Value pre =
      m.snapshot_json(at(1100.0)).at("backends").at("s").at("prefill");
  const auto r2 = [](double v) { return std::round(v * 100.0) / 100.0; };
  CHECK_EQ(pre.at("n").as_double(0.0), r2(mm.n));    // bit-identical mirror:
  CHECK_EQ(pre.at("sx").as_double(0.0), r2(mm.sx));  // the backward feeds
  CHECK_EQ(pre.at("sxx").as_double(0.0), r2(mm.sxx));  // froze the weight (dt
  CHECK_EQ(pre.at("sxy").as_double(0.0), r2(mm.sxy));  // < 0 ⇒ w = 1) and the
  // forward jump decayed from the REWOUND last (600 s, not 100) — the
  // equality to the mirror is the whole pin; n lands at ≈ 2.41, which the
  // mirror shows and an idealised "nothing may decay" guess would get wrong.

  // A flood of years (1e9 s ≈ 31.7 YEARS — the ceiling is the clock's own
  // ns rep at ≈ 9.2e9 s, and this stays inside it; ~1.67e6 half-lives is
  // all the decay anyone can prove): the weight underflows to 0, the fit
  // REBOOTS at n = 1 with the newcomer — the gate closes, both reads deny,
  // nothing NaNs.
  m.ingest("s", sample_of(500, 650.0), at(1e9));
  const json::Value far =
      m.snapshot_json(at(1e9)).at("backends").at("s").at("prefill");
  CHECK_EQ(far.at("n").as_double(0.0), 1.0);
  CHECK_EQ(far.at("sx").as_double(0.0), 500.0);
  double v = 0.0, f = 0.0;
  CHECK_FALSE(m.prefill_tps("s", v));   // n = 1: both gates shut
  CHECK_FALSE(m.prefill_floor("s", f));
}

// ---------------------------------------------------------------------------
// Cancellation dust, pinned as the OBSERVED ladder it is (a tradeoff, not a
// bug — the truth here is x ≈ 1e9 tokens, unphysical, chosen so the
// subtraction n·Σx² − (Σx)² is dominated by rounding; a real ≤ 1e5-token
// fleet sits two orders of magnitude away from this lever). Feeding 10×x₁ +
// 10×x₂ with y ≡ 500 + 0.5x (truth: slope 0.5, floor 400 ms) and gap
// δ = (x₂−x₁)/x₁:
//   δ = 1e-6 (den/(n·sxx) ≈ 2.5e-13, BELOW kFitDenRel): kFitDenRel's dust
//     floor denies — constant-with-jitter x fits nothing;
//   δ ∈ {3e-6, 1e-5}: den clears the dust floor, but the dust-amplified
//     slope (error ~1e-4 relative) levers the intercept NEGATIVE through
//     x̄ ≈ 1e9 — and the intercept ≥ 0 gate denies: a dust fit cannot
//     charge a floor;
//   δ = 1e-4: the fit is ACCEPTED — slope error 2.6e-7, but the intercept
//     carries slope_err × x̄ ≈ 130 ms of error: the observed floor_ms is
//     368.9 against a truth of 400 (8% off). Accepted: the residual error
//     is bounded by cancellation-noise × x̄, and the rate (what t_pre
//     divides by) keeps 7 good digits.
// And the healthy twin: alternating EXTREMES (x ∈ {1, 1e15}, y on the truth
// line) is the opposite corner — den is enormous, no cancellation, the fit
// lands within 1% of truth despite sxx ≈ 1e30.
TEST(cancellation_dust_is_denied_or_bounded_alternating_extremes_is_fit) {
  const double slope_tol[4] = {1e-8, 1e-4, 0.0, 0.0};  // per δ below
  const double delta[4] = {1e-3, 1e-4, 1e-5, 1e-6};
  const bool want_fitted[4] = {true, true, false, false};
  double v = 0.0, f = 0.0;
  for (int c = 0; c < 4; ++c) {
    PerfModel m{on_cfg(2)};  // gates 4/8: every denial below is a DATA gate
    const int64_t a = 1000000000LL;
    const int64_t b = static_cast<int64_t>(1000000000.0 * (1.0 + delta[c]));
    REQUIRE(a != b);
    for (int i = 0; i < 10; ++i)
      m.ingest("s", sample_of(a, 500.0 + 0.5 * static_cast<double>(a)), at(100.0));
    for (int i = 0; i < 10; ++i)
      m.ingest("s", sample_of(b, 500.0 + 0.5 * static_cast<double>(b)), at(100.0));
    const bool got = m.prefill_tps("s", v);
    CHECK_EQ_MSG(got, want_fitted[c],
                 std::string("delta=") + std::to_string(delta[c]));
    if (got) {
      CHECK(fabs(v - 2000.0) <= 2000.0 * slope_tol[c]);
      // rate 2000 tok/s = slope 0.5 within the row's tolerance (c=1: dust
      // amplified, still 4 good digits).
      REQUIRE(m.prefill_floor("s", f));  // the floor gate (8) is open at n=20
      if (c == 1) {  // the observed intercept error, pinned, not idealised:
        CHECK(fabs(f - 0.3689) < 0.002);  // 368.9 ms observed vs 400 truth
        CHECK(f >= 0.0);                  // the gate invariant that matters
      }
    } else {
      CHECK_FALSE(m.prefill_floor("s", f));
    }
  }
  // The healthy extreme-alternation (no dust anywhere):
  PerfModel ex{on_cfg()};
  for (int i = 0; i < 100; ++i) {
    const double x = i % 2 ? 1e15 : 1.0;
    ex.ingest("s", sample_of(static_cast<int64_t>(x), 400.0 + 0.2 * x), at(100.0 + static_cast<double>(i)));
  }
  REQUIRE(ex.prefill_tps("s", v));
  CHECK(fabs(v - 5000.0) < 5000.0 * 0.01);   // slope 0.2 within 1%
  REQUIRE(ex.prefill_floor("s", f));
  CHECK(fabs(f - 0.4) < 0.4 * 0.01);         // floor 400 ms within 1%
}

// ---------------------------------------------------------------------------
// Sample spam. With decay (dt = 1 s, half-life 600) the discounted count is
// a geometric series: n CONVERGES to 1/(1−w) ≈ 866 and stays there over
// 50 000 samples — the estimator's memory is O(1) doubles, and neither the
// sums nor the rendered document grow with history. Without decay (all at
// one instant — the idempotent-redelivery discipline, shared with
// Ewma::update) n counts EVERY sample: linear in the spam, BY DESIGN, and
// still bounded by the wall the count itself is (uint64-scale); the fit
// keeps answering finite numbers because the SUMS share the same growth.
TEST(sample_spam_saturates_with_decay_and_counts_without_it) {
  PerfModel decayed{on_cfg()};
  for (int i = 0; i < 50000; ++i)
    decayed.ingest("s", sample_of(i % 2 ? 1000 : 200, i % 2 ? 900.0 : 500.0),
                   at(static_cast<double>(i)));
  const json::Value a =
      decayed.snapshot_json(at(50000.0)).at("backends").at("s").at("prefill");
  CHECK(a.at("n").as_double(0.0) > 865.0 && a.at("n").as_double(0.0) < 867.0);
  CHECK(a.at("n").as_double(0.0) == 866.12);  // the equilibrium, as rendered
  CHECK(a.at("fitted").as_bool(false));
  double v = 0.0, f = 0.0;
  REQUIRE(decayed.prefill_tps("s", v));
  CHECK(v > 1000.0 && std::isfinite(v));
  REQUIRE(decayed.prefill_floor("s", f));
  CHECK(f > 0.3 && f < 0.5);

  PerfModel piled{on_cfg()};
  for (int i = 0; i < 50000; ++i)
    piled.ingest("s", sample_of(i % 2 ? 1000 : 200, i % 2 ? 900.0 : 500.0), at(7.0));
  const json::Value b =
      piled.snapshot_json(at(7.0)).at("backends").at("s").at("prefill");
  CHECK_EQ(b.at("n").as_double(0.0), 50000.0);  // counted, by doctrine
  CHECK(b.at("sxx").as_double(0.0) == 2.6e10);  // linear, finite, renders
  REQUIRE(piled.prefill_tps("s", v));            // the fit still fits
  CHECK_EQ(v, 2000.0);                           // slope 0.5 — 50k points
  REQUIRE(piled.prefill_floor("s", f));          // on one exact line
  CHECK_EQ(f, 0.4);
}

// ---------------------------------------------------------------------------
// Single-turn leverage, pinned as OBSERVED (design tradeoff, NOT changed):
// the fit is an exponentially-weighted least squares with no robust loss —
// a workplan §step-0 honesty note already says one point can be leverage
// rather than evidence, and these are the numbers that note buys. A warm
// fitted box (truth f = 400 ms, r = 5000 tok/s) takes ONE 100 000-token
// turn reported at 200 000 ms (a 1000-token/s disaster, or a lie):
//   * both reads go FALSE — the outlier drags the LS intercept negative,
//     and negative floors are denied, never charged (§4.1);
//   * the mute lasts ~2.9 h of steady 1 turn/s traffic (≈17.5 half-lives:
//     the outlier's x²-leverage must decay ~4 orders before the dust floor
//     reopens) — and when the reads re-open they are GATE-VALID but wrong
//     (observed 1114 tok/s / 0.4 ms against a truth of 5000 / 400 ms),
//     converging back within 5% only ~6.7 h after the single turn;
//   * the other direction — a 100 000-token turn reported FAST (10 000 ms)
//     — keeps BOTH reads true while it dominates: observed rate 10 464
//     (2.1× high → t_pre UNDERcharged) and floor 0.4599 s (+15%). That
//     direction cannot be denied (slope > 0, intercept > 0 hold), so the
//     decay window IS the bound; both directions converge again.
// This is the accepted limitation of the two-parameter discounted fit —
// pinned so a future reader knows the mute is a fact, the wrongness is
// transient, and no gate violation (negative floor, non-finite rate) ever
// occurs in either direction.
TEST(single_turn_leverage_denies_or_biases_but_never_breaks_and_decays) {
  auto warm = [](PerfModel& m, int from, int to) {
    for (int i = from; i < to; ++i) {
      const double x = i % 2 ? 1000.0 : 150.0;
      m.ingest("s", sample_of(static_cast<int64_t>(x), 400.0 + 0.2 * x),
               at(251.0 + static_cast<double>(i)));
    }
  };
  PerfModel m{on_cfg()};
  for (int i = 0; i < 100; ++i) {
    const double x = i % 2 ? 1000.0 : 150.0;
    m.ingest("s", sample_of(static_cast<int64_t>(x), 400.0 + 0.2 * x), at(100.0 + static_cast<double>(i)));
  }
  double v = 0.0, f = 0.0;
  REQUIRE(m.prefill_tps("s", v));
  REQUIRE(m.prefill_floor("s", f));
  CHECK(fabs(v - 5000.0) < 500.0 && fabs(f - 0.4) < 0.04);

  m.ingest("s", sample_of(100000, 2.0e8), at(250.0));
  CHECK_FALSE(m.prefill_tps("s", v));   // denied (negative intercept), and
  CHECK_FALSE(m.prefill_floor("s", f)); // never a negative floor charged
  warm(m, 0, 1000);
  CHECK_FALSE(m.prefill_tps("s", v));   // still muted at +1000 s (~1.7 hl)
  int first = -1;
  for (int i = 1000; i < 24001; ++i) {
    warm(m, i, i + 1);
    if (m.prefill_tps("s", v)) {  // observed reopening window ~10 484:
      first = i;
      break;
    }
  }
  CHECK(first > 8000 && first < 16000);  // the mute is long; the comment
  // says why; the assertions say it is BOUNDED — and every re-opened
  // answer is gate-valid:
  REQUIRE(first > 0);
  // The transition answers are gate-VALID (that much is invariant) even
  // while they are numerically wrong (observed at first reopen: 1114 tok/s,
  // 0.4 ms floor) — the gates bound the damage, decay finishes the job:
  CHECK(v > 0.0 && std::isfinite(v));
  if (m.prefill_floor("s", f)) CHECK(f >= 0.0 && std::isfinite(f));
  warm(m, first + 1, 24001);
  REQUIRE(m.prefill_tps("s", v));
  REQUIRE(m.prefill_floor("s", f));
  CHECK(fabs(v - 5000.0) < 250.0);   // within 5% of truth by +24 000 s
  CHECK(fabs(f - 0.4) < 0.02);       // (converges exactly by +20 000)

  // The non-denying direction: fast-huge turn. Reads stay TRUE the whole
  // time — bias, bounded by the outlier's own y/x and the decay window.
  PerfModel up{on_cfg()};
  for (int i = 0; i < 100; ++i) {
    const double x = i % 2 ? 1000.0 : 150.0;
    up.ingest("s", sample_of(static_cast<int64_t>(x), 400.0 + 0.2 * x), at(100.0 + static_cast<double>(i)));
  }
  up.ingest("s", sample_of(100000, 10000.0), at(250.0));
  double v1 = 0.0, f1 = 0.0;
  REQUIRE(up.prefill_tps("s", v1));   // still answers…
  REQUIRE(up.prefill_floor("s", f1));
  CHECK(v1 > 5000.0 && v1 < 20000.0);  // observed 10 463.5: 2.1× high
  CHECK(f1 > 0.4 && f1 < 1.0);         // observed 0.4599 s: +15%
  for (int i = 0; i < 24000; ++i) {
    const double x = i % 2 ? 1000.0 : 150.0;
    up.ingest("s", sample_of(static_cast<int64_t>(x), 400.0 + 0.2 * x),
              at(251.0 + static_cast<double>(i)));
  }
  REQUIRE(up.prefill_tps("s", v1));
  REQUIRE(up.prefill_floor("s", f1));
  CHECK(fabs(v1 - 5000.0) < 250.0);   // and it decays back like the other
  CHECK(fabs(f1 - 0.4) < 0.02);       // direction did
}

TEST_MAIN()

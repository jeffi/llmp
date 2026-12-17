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

TEST_MAIN()

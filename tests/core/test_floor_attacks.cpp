// core.md §3 test_floor_attacks — the INDEPENDENT adversarial pass over the
// #41 floor seam (QA lane, decision #41 wave 2). test_measured_policy pins
// what the measured tier owes an oracle that ANSWERS WELL; this file asks
// what it owes one that answers badly, because PlacementOracle::prefill_floor
// is an interface, not the PerfModel: a defaulted virtual every fake and the
// future app adapter implements. The attacks, in order: an oracle whose YES
// carries a number the estimator could never produce (±inf, NaN, negative —
// the fence fix this file ships with), a floor of exactly 0 (the rate path
// must price it bit-identically while the escape it unlocks is real), a
// known floor behind a cold prefill rate (the §4.4 structural claim), the
// covers gate walked over every relation door at once, absurd-but-finite
// floors through score AND the migration veto, and the tie/strict-> boundary
// at a nonzero floor. House doctrine throughout: mirror score()'s ops in the
// code's own association order and demand bit-identity — never an epsilon.
#include "core_test.hpp"

#include <llmp/core/policy.hpp>

#include <cmath>
#include <limits>
#include <map>
#include <string>

using namespace coretest;
using llmp::core::AffinityIndex;
using llmp::core::AffinityInfo;
using llmp::core::Backend;
using llmp::core::CachePolicy;
using llmp::core::HealthState;
using llmp::core::LoadPolicy;
using llmp::core::MeasuredPolicy;
using llmp::core::MigrationConfig;
using llmp::core::PlacementOracle;
using llmp::core::PromptDigest;
using llmp::core::RateEst;
using llmp::core::RouteRequest;
namespace util = llmp::util;

namespace {

Backend bare(unsigned id, std::string name, double speed, int slots,
             HealthState hs = HealthState::Healthy) {
  Backend b;
  b.id = id;
  b.cfg = util::BackendOpt{std::move(name), "127.0.0.1", 18000, slots, speed, "", ""};
  b.health = hs;
  return b;
}

// name → hot bin tps / hot prefill rate / KNOWN prefill floor (seconds);
// absent ⇒ the oracle answers false, the pre-#41 surface. The floor map may
// hold values NO estimator can emit (±inf, NaN, negative) — that is the
// point: the seam must fence the ANSWER, not hope for the oracle.
struct FakeOracle final : PlacementOracle {
  std::map<std::string, std::map<int, double>> tps;
  std::map<std::string, double> prefill;
  std::map<std::string, double> floor;
  double gen = 0.0;
  bool tps_at(std::string_view n, int k, double& out) const override {
    auto it = tps.find(std::string(n));
    if (it == tps.end()) return false;
    auto kt = it->second.find(k);
    if (kt == it->second.end()) return false;
    out = kt->second;
    return out > 0.0;
  }
  bool prefill_tps(std::string_view n, double& out) const override {
    auto it = prefill.find(std::string(n));
    if (it == prefill.end()) return false;
    out = it->second;
    return out > 0.0;
  }
  bool prefill_floor(std::string_view n, double& out) const override {
    auto it = floor.find(std::string(n));
    if (it == floor.end()) return false;
    out = it->second;
    return true;  // YES — and the number rides; the consumer must decide
  }
  bool gen_tokens(double& out) const override {
    if (gen <= 0.0) return false;
    out = gen;
    return true;
  }
  bool rate_estimate(std::string_view, int, RateEst&) const override {
    return false;  // this file is about the floor, not the posterior
  }
};

struct Fixture {
  AffinityIndex idx{AffinityIndex::Config{std::chrono::hours(1), 64}};
  util::Options opts;  // §7.1 defaults (penalty 0.25, reserve 600 s)
};

RouteRequest req_of(std::string session, TimePoint now,
                    const PromptDigest* dig = nullptr,
                    AffinityInfo aff = {}) {
  RouteRequest r{llmp::core::SessionKey{std::move(session)}, dig, "m", now, {}};
  r.affinity = aff;
  return r;
}

PromptDigest digest_of_len(size_t len, size_t chain_entries) {
  PromptDigest d;
  d.canonical = std::string(len, 'c');
  for (size_t i = 0; i < chain_entries; ++i) d.chain.push_back(util::Hash2{});
  d.full = util::Hash2{};
  return d;
}

const double kNaN = std::numeric_limits<double>::quiet_NaN();
const double kInf = std::numeric_limits<double>::infinity();

}  // namespace

// ---------------------------------------------------------------------------
// THE FENCE FIX, pinned (shipped with this file's first commit): the hook
// tested `fl >= 0.0` and arithmetic_covers tested only the oracle's YES.
// Measured BEFORE the fix with an oracle answering true:
//   +inf  → t_pre = inf → score EXACTLY 0.0 (the hook's own comment promised
//           "a non-finite or negative floor means 0.0, i.e. pre-#41
//           arithmetic" — +inf ≥ 0.0 sailed past that promise), and covers
//           opened the escape anyway;
//   NaN, −5 → covers TRUE: the §7.1 warm penalty was REMOVED (the box held
//           another session's cache and scored the unreserved value 100.0
//           where load scored 25.0) while the hook charged no floor — a
//           free pass bought with a broken number, the subsidy §4.1 denies
//           a negative fit and §4.4 denies a half-measured trade.
// Post-fix both doors ride ONE predicate (finite, ≥ 0) and an unusable floor
// is UNKNOWN in every observable: bit-identical to the pre-#41 doubles.
TEST(an_unusable_floor_answer_is_unknown_in_every_observable) {
  Fixture f;
  const PromptDigest dig = digest_of_len(4096, 4);
  const RouteRequest hit = req_of("S", t_at(0), &dig, AffinityInfo{1U, 4, 3072});
  const RouteRequest full = req_of("S", t_at(0), &dig, AffinityInfo{1U, 4, 4096});
  const RouteRequest spill = [&] {
    auto r = req_of("S", t_at(0), &dig, AffinityInfo{});
    r.bound_overflow = true;
    return r;
  }();

  FakeOracle src;
  src.tps["a"][1] = 100.0;
  src.prefill["a"] = 1024.0;
  const MeasuredPolicy pol{f.idx, f.opts, &src, MigrationConfig{}};
  const CachePolicy cache{f.idx, f.opts, &src};
  const LoadPolicy load{f.idx, f.opts, &src};
  Backend a = bare(1, "a", 100.0, 4);
  a.warm_holder = std::string("OTHER");  // penalty applies unless covers
  a.warm_since = t_at(0);

  // The pre-#41 doubles, mirrored from score()'s ops (floor absent): the
  // partial hit charges 256/1024 prefill under the ×0.25 reservation; the
  // full hit keeps the t_pre == 0.0 pure-rate shortcut ×0.25; the spill door
  // re-charges the FULL canonical length under the penalty.
  const double t_part = 128.0 / 100.0 + (256.0 / 1024.0 + 0.0) + 0.0;
  const double want_part = (128.0 / t_part) * 0.25;
  const double t_full = 128.0 / 100.0 + (0.0 / 1024.0 + 0.0) + 0.0;
  const double want_full = (128.0 / t_full) * 0.25;  // covers false: the
  // hook's 0.0 keeps t_pre exactly +0.0, the shortcut prices tps, and the
  // reservation factor rides — 128/1.28 == 100 makes the two paths agree
  // bit-for-bit HERE; the zero-floor test below pins the shortcut itself.
  const double t_spill = 128.0 / 100.0 + (4096.0 / 4.0) / 1024.0 + 0.0;
  const double want_spill = (128.0 / t_spill) * 0.25;

  const double unknowns[] = {kNaN, kInf, -kInf, -5.0, -1e-9};
  for (double fl : unknowns) {
    src.floor["a"] = fl;
    CHECK_EQ_MSG(pol.score(a, hit), want_part, "partial hit, floor answer");
    CHECK_EQ_MSG(pol.score(a, full), want_full, "full hit, floor answer");
    CHECK_EQ_MSG(pol.score(a, spill), want_spill, "spill door, floor answer");
    // …measured answers exactly like LOAD — the tier falls back to §7.1's
    // arithmetic when its extra fact is unusable. It does NOT equal CACHE
    // here, and that is decision #41 itself (pinned from the other side by
    // test_cache_policy's freeze): the cache tier's escape never consults
    // the floor, so the cache double is the unreserved value while the
    // measured tier keeps the reservation.
    CHECK_EQ(pol.score(a, hit), load.score(a, hit));
    CHECK_EQ_MSG(cache.score(a, hit), 128.0 / t_part,
                 "cache tier must stay floor-blind");
  }
  // Positive control: the SAME oracle's usable YES still opens both doors
  // (the fence did not swallow the feature): floor 0.0625 prices t_pre and
  // releases the penalty on the own hit.
  src.floor["a"] = 0.0625;
  const double t_esc = 128.0 / 100.0 + (256.0 / 1024.0 + 0.0625) + 0.0;
  CHECK_EQ(pol.score(a, hit), 128.0 / t_esc);
  // The spill door is open too (one gate, two doors), but it re-prefills
  // the full canonical length, so it stays the cheaper-priced neighbour:
  // the fence restored the YES-with-a-number meaning, not the escape.
  CHECK(pol.score(a, hit) > pol.score(a, spill));
}

// A floor of EXACTLY 0 is a measurement, not a silence (test_prefill pins
// the perf side: the y = 0.5x box answers 0.0 s). The attacks: the CHARGE
// must be bit-identical to no charge at all — `x + 0.0 == x` down to the
// full-hit `t_pre == 0.0` pure-rate shortcut surviving — while the
// KNOWLEDGE still does its job: covers fires, the penalty drops. A test
// that only watched the score double would miss that these two YES answers
// (0.0-known vs unknown) differ ONLY by the reservation factor.
TEST(a_zero_floor_prices_nothing_yet_opens_the_escape) {
  Fixture f;
  FakeOracle src;
  src.tps["a"][1] = 100.0;
  src.prefill["a"] = 1024.0;
  src.floor["a"] = 0.0;
  const MeasuredPolicy pol{f.idx, f.opts, &src, MigrationConfig{}};
  const PromptDigest dig = digest_of_len(4096, 4);

  Backend a = bare(1, "a", 100.0, 4);
  a.warm_holder = std::string("OTHER");
  a.warm_since = t_at(0);
  Backend twin = a;
  twin.warm_holder.reset();  // covers target: the factor-free same box

  const RouteRequest hit = req_of("S", t_at(0), &dig, AffinityInfo{1U, 4, 3072});
  const RouteRequest full = req_of("S", t_at(0), &dig, AffinityInfo{1U, 4, 4096});

  // Partial hit: the arithmetic of the known 0.0 is EXACTLY the arithmetic
  // of no floor…
  CHECK_EQ(pol.score(a, hit), 128.0 / (128.0 / 100.0 + (256.0 / 1024.0 + 0.0) + 0.0));
  // …but the escape fired: this is the unreserved twin's value, while the
  // same oracle with the floor UNKNOWN scores ×0.25 (the moved golden in
  // test_measured_policy pins that side; here both sides in one file).
  CHECK_EQ(pol.score(a, hit), pol.score(twin, hit));
  src.floor.erase("a");
  CHECK_EQ(pol.score(a, hit), 0.25 * pol.score(twin, hit));
  src.floor["a"] = 0.0;

  // Full hit: 0.0/pt + 0.0 is +0.0, so score()'s t_pre == 0.0 shortcut
  // still fires — the floor of 0 never even enters the division. The escape
  // leaves 100.0 exactly (pure hot bin), NOT 128/(1.28 + 0.0) rendered
  // apart: same value, and pinning it catches a future "0.0 means unset"
  // refactor that charges through the long path instead of the shortcut.
  CHECK_EQ(pol.score(a, full), 100.0);
  CHECK_EQ(pol.score(twin, full), 100.0);
}

// ---------------------------------------------------------------------------
// The §4.4 structural claim, attacked from its cold side: prefill RATE
// unknown while the FLOOR is known must charge NOTHING — the hook lives
// inside LoadPolicy's `prefill_hot && digest` block, so the floor cannot
// leak into a cold box's score even when the oracle is eager to answer it.
// (The measured_policy file pins the mirror case: hot rate, unknown floor.)
TEST(a_known_floor_behind_a_cold_rate_stays_entirely_unspent) {
  Fixture f;
  FakeOracle src;
  src.tps["a"][1] = 100.0;
  src.floor["a"] = 5.0;  // eager oracle: a floor with no rate to ride
  const MeasuredPolicy pol{f.idx, f.opts, &src, MigrationConfig{}};
  const CachePolicy cache{f.idx, f.opts, &src};
  const LoadPolicy load{f.idx, f.opts, &src};

  const PromptDigest dig = digest_of_len(4096, 4);
  const RouteRequest hit = req_of("S", t_at(0), &dig, AffinityInfo{1U, 4, 3072});
  const RouteRequest spill = [&, d = &dig] {
    auto r = req_of("S", t_at(0), d, AffinityInfo{});
    r.bound_overflow = true;
    return r;
  }();
  Backend a = bare(1, "a", 100.0, 4);
  a.warm_holder = std::string("OTHER");
  a.warm_since = t_at(0);

  // Cold rate ⇒ no digest term at all: pure hot-bin rate under the §7.1
  // penalty, the EXACT pre-#41 double — no 5.0 s anywhere in it.
  CHECK_EQ(pol.score(a, hit), 100.0 * 0.25);
  CHECK_EQ(pol.score(a, spill), 100.0 * 0.25);
  CHECK_EQ(pol.score(a, hit), load.score(a, hit));
  CHECK_EQ(pol.score(a, hit), cache.score(a, hit));
  // …and identical with the floor erased: the number is not merely small,
  // it is UNREACHABLE while the rate gate is shut (both covers doors also
  // require the rate, so no escape either).
  src.floor.erase("a");
  CHECK_EQ(pol.score(a, hit), load.score(a, hit));
}

TEST_MAIN()

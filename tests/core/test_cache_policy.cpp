// core.md §3 test_cache_policy — M6e cache tier (llmp-spec §7.1, self-
// tuning.md §17, decision #37): CachePolicy == LoadPolicy except that the
// BINARY warm penalty is dropped exactly where the stay-warm vs move trade
// is priced for the request↔candidate pair:
//   priced   = digest present + hot prefill_tps + hot tps@k_after on THAT
//              candidate + cache relationship (chain hit lands on the
//              candidate itself, or the scoring pass is a bound-overflow
//              spill);
//   anything unpriced ⇒ §7.1 penalty VERBATIM (cold doctrine: an empty
//   model makes the cache tier bit-identical to load, and load's all-cold
//   bit-identical to StaticWeightPolicy).
// Gating is PER CANDIDATE: a measured box may escape while its unmeasured
// neighbour keeps the penalty in the same selection pass.
// #41 FREEZE: the measured tier tightens arithmetic_covers (the trade needs
// a known floor too) by OVERRIDE, not here — CachePolicy's own answer is
// frozen: it never reads prefill_floor, at this tier a hot prefill_tps and
// a hot bin still price the trade exactly as decision #37 shipped them.
#include "core_test.hpp"

#include <llmp/core/policy.hpp>
#include <llmp/util/options.hpp>

#include <map>
#include <string>

using namespace coretest;
using llmp::core::AffinityIndex;
using llmp::core::AffinityInfo;
using llmp::core::Backend;
using llmp::core::CachePolicy;
using llmp::core::HealthState;
using llmp::core::LoadPolicy;
using llmp::core::PlacementOracle;
using llmp::core::PromptDigest;
using llmp::core::RouteRequest;
using llmp::core::StaticWeightPolicy;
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

// A backend holding ANOTHER session's warm cache, inside the reserve window.
Backend warm_held(unsigned id, std::string name, double speed) {
  auto b = bare(id, std::move(name), speed, 4);
  b.warm_holder = std::string("OTHER");
  b.warm_since = t_at(0);  // req now == t_at(0): inside the 600 s window
  return b;
}

struct FakeOracle final : PlacementOracle {
  std::map<std::string, std::map<int, double>> tps;
  std::map<std::string, double> prefill;
  std::map<std::string, double> floor;  // #41: settable, but cache tier must
                                        // NEVER consult it (freeze fence)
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
    return true;
  }
  bool gen_tokens(double& out) const override {
    if (gen <= 0.0) return false;
    out = gen;
    return true;
  }
};

struct Fixture {
  AffinityIndex idx{AffinityIndex::Config{std::chrono::hours(1), 64}};
  util::Options opts;  // penalty 0.25, reserve 600 s (defaults)
  StaticWeightPolicy base{idx, opts};
};

RouteRequest req_of(const PromptDigest* dig = nullptr, AffinityInfo aff = {},
                    bool overflow = false) {
  RouteRequest r{llmp::core::SessionKey{std::string("S")}, dig, "m", t_at(0), {}};
  r.affinity = aff;
  r.bound_overflow = overflow;
  return r;
}

PromptDigest digest_of_len(size_t len, size_t chain_entries) {
  PromptDigest d;
  d.canonical = std::string(len, 'c');
  for (size_t i = 0; i < chain_entries; ++i) d.chain.push_back(util::Hash2{});
  d.full = util::Hash2{};
  return d;
}

// Oracle where "a" is fully priced at k=1 and "b" is fully cold.
FakeOracle priced_a() {
  FakeOracle o;
  o.tps["a"][1] = 100.0;
  o.prefill["a"] = 100.0;
  return o;
}

}  // namespace

TEST(cold_model_is_load_policy_verbatim) {
  Fixture f;
  FakeOracle empty;
  LoadPolicy load{f.idx, f.opts, &empty};
  CachePolicy cache{f.idx, f.opts, &empty};
  const PromptDigest dig = digest_of_len(4000, 4);
  const RouteRequest reqs[] = {
      req_of(), req_of(&dig, AffinityInfo{1U, 3, 3072}),
      req_of(&dig, AffinityInfo{}, true)};  // hit + overflow: still cold-priced
  const Backend cands[] = {warm_held(1, "a", 100.0), warm_held(2, "b", 40.0),
                           bare(3, "c", 60.0, 4),
                           [&] { auto x = bare(4, "d", 10.0, 2);
                                 x.active = 2; return x; }(),
                           bare(5, "e", 10.0, 2, HealthState::Unhealthy)};
  for (const RouteRequest& r : reqs)
    for (const Backend& c : cands) {
      // EXACT doubles: an empty model prices nothing ⇒ penalty stays, and
      // load's all-cold path is the §7.1 value again.
      CHECK_EQ_MSG(cache.score(c, r), load.score(c, r),
                   std::string("cold cache!=load on ") + c.cfg.name);
      CHECK_EQ_MSG(load.score(c, r), f.base.score(c, r), "load!=static cold");
    }
}

TEST(partial_pricing_keeps_the_penalty) {
  Fixture f;
  const PromptDigest dig = digest_of_len(4000, 4);
  const RouteRequest hit = req_of(&dig, AffinityInfo{1U, 3, 3072});
  // tps hot, prefill COLD:
  FakeOracle tps_only;
  tps_only.tps["a"][1] = 100.0;
  LoadPolicy load1{f.idx, f.opts, &tps_only};
  CachePolicy cache1{f.idx, f.opts, &tps_only};
  CHECK_EQ(cache1.score(warm_held(1, "a", 100.0), hit),
           load1.score(warm_held(1, "a", 100.0), hit));
  // prefill hot, tps COLD at k_after:
  FakeOracle pre_only;
  pre_only.prefill["a"] = 100.0;
  LoadPolicy load2{f.idx, f.opts, &pre_only};
  CachePolicy cache2{f.idx, f.opts, &pre_only};
  CHECK_EQ(cache2.score(warm_held(1, "a", 100.0), hit),
           load2.score(warm_held(1, "a", 100.0), hit));
  // Everything hot but NO digest (synth/queued path): nothing to price.
  FakeOracle full = priced_a();
  LoadPolicy load3{f.idx, f.opts, &full};
  CachePolicy cache3{f.idx, f.opts, &full};
  const Backend w = warm_held(1, "a", 100.0);
  CHECK_EQ(cache3.score(w, req_of()), load3.score(w, req_of()));
  CHECK_EQ_MSG(cache3.score(w, req_of(nullptr, {}, true)),
               load3.score(w, req_of(nullptr, {}, true)),
               "overflow without a digest must not escape the penalty");
}

TEST(shared_prefix_hit_escapes_a_strangers_reservation) {
  Fixture f;
  FakeOracle src = priced_a();
  LoadPolicy load{f.idx, f.opts, &src};
  CachePolicy cache{f.idx, f.opts, &src};
  const PromptDigest dig = digest_of_len(4000, 4);
  const Backend a = warm_held(1, "a", 100.0);

  // The request's chain hits THIS candidate (shared-prefix team): arithmetic
  // covers ⇒ factor 1.0 — exactly the load score with the 0.25 lifted.
  const RouteRequest hit = req_of(&dig, AffinityInfo{1U, 3, 3072});
  const double ls = load.score(a, hit);
  const double cs = cache.score(a, hit);
  CHECK(ls > 0.0);
  CHECK_EQ_MSG(cs, ls * 4.0, "escape must be the penalty removed, nothing else");
  // Same request shape WITHOUT the hit (the hit belongs to another backend):
  // relationship unpriced ⇒ penalty stays, cache == load exactly.
  const RouteRequest stray = req_of(&dig, AffinityInfo{9U, 3, 3072});
  CHECK_EQ(cache.score(a, stray), load.score(a, stray));
  const RouteRequest plain = req_of(&dig, AffinityInfo{});
  CHECK_EQ(cache.score(a, plain), load.score(a, plain));
}

TEST(bound_overflow_escapes_the_third_party_penalty) {
  Fixture f;
  FakeOracle src = priced_a();
  LoadPolicy load{f.idx, f.opts, &src};
  CachePolicy cache{f.idx, f.opts, &src};
  const PromptDigest dig = digest_of_len(4000, 4);
  const Backend a = warm_held(1, "a", 100.0);
  // Spilling a bound session's overflow (no hit on this candidate, but the
  // pass IS the spill): the arithmetic decides.
  const RouteRequest spill = req_of(&dig, AffinityInfo{}, true);
  CHECK_EQ_MSG(cache.score(a, spill), load.score(a, spill) * 4.0,
               "bound-overflow spill must be priced, not penalized");
}

TEST(gating_is_per_candidate_in_one_pass) {
  Fixture f;
  FakeOracle src = priced_a();
  LoadPolicy load{f.idx, f.opts, &src};
  CachePolicy cache{f.idx, f.opts, &src};
  const PromptDigest dig = digest_of_len(4000, 4);
  const RouteRequest spill = req_of(&dig, AffinityInfo{}, true);
  // "a" measured ⇒ escapes; "b" unmeasured ⇒ keeps its penalty — same pass.
  CHECK_EQ(cache.score(warm_held(1, "a", 100.0), spill) * 0.25,
           load.score(warm_held(1, "a", 100.0), spill));
  const Backend b = warm_held(2, "b", 40.0);
  CHECK_EQ(cache.score(b, spill), load.score(b, spill));
  // The §7.1 result stands for b even against load's ranking: b's value is
  // 40×0.25 = 10 in BOTH tiers (b is genuinely unpriced, not forgiven).
  CHECK_EQ(cache.score(b, spill), 10.0);
}

// FREEZE FENCE — decision #41. The tightening "the §7.1 penalty is priced
// away only when the floor is known too" is a MeasuredPolicy override;
// CachePolicy's OWN answer (everything this file ever pinned) must not move
// when the oracle gains prefill_floor — either way. If the tightening ever
// moves into CachePolicy, or a floor charge ever enters this tier's t_pre,
// these doubles fail.
TEST(freeze_cache_tier_covers_answer_is_unchanged) {
  Fixture f;
  const PromptDigest dig = digest_of_len(4000, 4);
  const RouteRequest hit = req_of(&dig, AffinityInfo{1U, 3, 3072});

  FakeOracle src = priced_a();  // fully priced, floor UNKNOWN: pre-#41 surface
  LoadPolicy load{f.idx, f.opts, &src};
  CachePolicy cache{f.idx, f.opts, &src};
  const Backend a = warm_held(1, "a", 100.0);
  const double escaped = cache.score(a, hit);
  CHECK(escaped > 0.0);
  CHECK_EQ(escaped, load.score(a, hit) * 4.0);  // escape alive: penalty lifted
  // An ANSWERED floor changes nothing here: same doubles (the cache tier
  // never asks, so neither covers nor t_pre can move).
  src.floor["a"] = 0.0625;
  CHECK_EQ(cache.score(a, hit), escaped);
  CHECK_EQ(load.score(a, hit) * 4.0, escaped);
  // And the unpriced neighbour still carries its §7.1 value in both tiers,
  // floor answered or not (per-candidate gating, bit-identical to #37):
  const Backend b = warm_held(2, "b", 40.0);
  CHECK_EQ(cache.score(b, hit), load.score(b, hit));
  CHECK_EQ(cache.score(b, hit), 10.0);  // 40 × 0.25, the §7.1 value
}

TEST_MAIN()

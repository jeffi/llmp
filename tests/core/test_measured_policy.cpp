// core.md §3 test_measured_policy — M7 measured tier (llmp-spec §7.1, decision
// #39): cache scoring with the Kalman posterior filling COLD bins. The
// load-bearing doctrines pinned here:
//   * ALL-COLD (no trusted posterior anywhere) is bit-identical to
//     CachePolicy/LoadPolicy/StaticWeightPolicy — the doctrine survives at the
//     TOP tier unamended, exact doubles, same ties;
//   * a HOT bin is used VERBATIM — the lower tiers' pinned placements survive
//     at `measured`, and a hot candidate carries NO optimism multiplier;
//   * the optimism multiplier exp(0.5·σ_log) lands on the SCORE of a
//     posterior-sourced candidate, never inside the rate: the queue and
//     prefill terms of T(b) divide by the raw posterior mean, so optimism can
//     never make a congested queue or a cold cache look cheap;
//   * the anti-exile flip: an exiled box whose σ regrew eventually outscores
//     the incumbent's hot truth, and re-probing collapses it back;
//   * filters short-circuit before EVERY oracle read (score stays under L3).
// The oracle here is a fake; the PerfModel adapter and end-to-end placement
// are pinned by tests/integration/test_tune_measured.
#include "core_test.hpp"

#include <llmp/core/policy.hpp>
#include <llmp/util/options.hpp>

#include <cmath>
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
using llmp::core::SelectionPolicy;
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

// name → k → hot bin tps; name → {trusted posterior level, σ} (absent name
// or `trusted == false` ⇒ rate_estimate answers false: the gate is closed);
// name → hot prefill tps; gen > 0 ⇒ hot tokens_est. `calls` counts EVERY
// oracle read: filtered candidates must produce zero.
struct FakeOracle final : PlacementOracle {
  struct Rate {
    double tps = 0.0;
    double sigma = 0.0;
    bool trusted = true;
  };
  std::map<std::string, std::map<int, double>> tps;
  std::map<std::string, double> prefill;
  std::map<std::string, Rate> rate;
  double gen = 0.0;
  mutable int calls = 0;
  bool tps_at(std::string_view n, int k, double& out) const override {
    ++calls;
    auto it = tps.find(std::string(n));
    if (it == tps.end()) return false;
    auto kt = it->second.find(k);
    if (kt == it->second.end()) return false;
    out = kt->second;
    return out > 0.0;
  }
  bool prefill_tps(std::string_view n, double& out) const override {
    ++calls;
    auto it = prefill.find(std::string(n));
    if (it == prefill.end()) return false;
    out = it->second;
    return out > 0.0;
  }
  bool gen_tokens(double& out) const override {
    ++calls;
    if (gen <= 0.0) return false;
    out = gen;
    return true;
  }
  bool rate_estimate(std::string_view n, int, RateEst& out) const override {
    ++calls;
    auto it = rate.find(std::string(n));
    if (it == rate.end() || !it->second.trusted || it->second.tps <= 0.0)
      return false;
    out.tps = it->second.tps;
    out.sigma_log = it->second.sigma;
    return true;
  }
};

struct Fixture {
  AffinityIndex idx{AffinityIndex::Config{std::chrono::hours(1), 64}};
  util::Options opts;  // §7.1 defaults (penalty 0.25, reserve 600 s)
};

MeasuredPolicy measured(const Fixture& f, const PlacementOracle* o) {
  return {f.idx, f.opts, o, MigrationConfig{}};
}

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

}  // namespace

TEST(all_cold_is_bit_identical_to_static_and_cache) {
  Fixture f;
  FakeOracle empty;

  // Every shape an unbound or spilled request can take, and every filter.
  const PromptDigest dig = digest_of_len(4000, 4);
  const RouteRequest plain = req_of("S", t_at(0));
  const RouteRequest warmhit =
      req_of("S", t_at(0), &dig, AffinityInfo{1U, 3, 3072});
  const RouteRequest blacklisted = [] {
    auto r = req_of("S", t_at(0));
    r.exclude = {1U};
    return r;
  }();

  const Backend cands[] = {
      bare(1, "a", 100.0, 2), bare(2, "b", 0.25, 1),
      [&] { auto x = bare(3, "c", 40.0, 4); x.active = 3; return x; }(),
      [&] { auto x = bare(9, "wide", 8.0, 16);  // k_after 11: no bin answers,
                                                // prior must stay unclamped
                x.active = 10; return x; }(),
      [&] { auto x = bare(4, "d", 2.0, 2);
            x.warm_holder = std::string("OTHER");
            x.warm_since = t_at(0); return x; }(),
      bare(5, "e", 10.0, 2, HealthState::Unknown),
      bare(6, "f", 10.0, 2, HealthState::Unhealthy),
  };
  StaticWeightPolicy base{f.idx, f.opts};
  for (const RouteRequest* rr : {&plain, &warmhit, &blacklisted}) {
    const MeasuredPolicy pol = measured(f, &empty);
    const MeasuredPolicy no_orc = measured(f, nullptr);
    const CachePolicy cache{f.idx, f.opts, &empty};
    for (const Backend& c : cands) {
      // EXACT doubles — no epsilon: the all-cold path runs the same ops.
      CHECK_EQ_MSG(pol.score(c, *rr), base.score(c, *rr),
                   std::string("cold mismatch on ") + c.cfg.name);
      CHECK_EQ_MSG(pol.score(c, *rr), cache.score(c, *rr),
                   std::string("cache mismatch on ") + c.cfg.name);
      CHECK_EQ_MSG(no_orc.score(c, *rr), base.score(c, *rr),
                   std::string("null-oracle mismatch on ") + c.cfg.name);
    }
  }
}

TEST(hot_bin_wins_verbatim_and_carries_no_optimism) {
  Fixture f;
  FakeOracle src;
  src.tps["a"][2] = 30.0;              // hot truth at k=2
  src.rate["a"] = {999.0, 1.0};        // posterior DISAGREES wildly — the bin
                                       // must win, multiplier must not fire
  const MeasuredPolicy pol = measured(f, &src);

  Backend a = bare(1, "a", 100.0, 4);
  a.active = 1;                        // k_after 2
  CHECK_EQ(pol.score(a, req_of("S", t_at(0))), 30.0);
  // Warm penalty multiplies the BIN value exactly as §7.1 (no optimism term):
  a.warm_holder = std::string("OTHER");
  a.warm_since = t_at(0);
  CHECK_EQ(pol.score(a, req_of("S", t_at(0))), 30.0 * 0.25);
  // k=1 has no bin here: the posterior answers for the cold bin instead,
  // optimism and all (the swap is per-bin, per §7.1's read order).
  a.active = 0;
  a.warm_holder.reset();
  CHECK_EQ(pol.score(a, req_of("S", t_at(0))), 999.0 * std::exp(0.5 * 1.0));
}

TEST(cold_bin_trusted_posterior_carries_rate_and_optimism) {
  Fixture f;
  FakeOracle src;
  src.rate["a"] = {40.0, 0.2};
  const MeasuredPolicy pol = measured(f, &src);

  Backend a = bare(1, "a", 100.0, 4);  // the lying hint must be gone
  // Pure-rate path (no digest, no queue): the score IS the posterior rate
  // times exp(0.5·σ) — same multiplication order as score().
  CHECK_EQ(pol.score(a, req_of("S", t_at(0))), 40.0 * std::exp(0.5 * 0.2));
  // Warm penalty applies to the posterior-sourced rate exactly like §7.1:
  // penalty first inside CachePolicy::score, optimism as the outer multiply.
  a.warm_holder = std::string("OTHER");
  a.warm_since = t_at(0);
  CHECK_EQ(pol.score(a, req_of("S", t_at(0))),
           (40.0 * 0.25) * std::exp(0.5 * 0.2));
  // The untrusted gate falls back BIT-IDENTICALLY (the doctrine): gate closed
  // ⇒ the 100/1 cold prior stands, no multiplier anywhere.
  src.rate["a"].trusted = false;
  a.warm_holder.reset();
  CHECK_EQ(pol.score(a, req_of("S", t_at(0))), 100.0);
}

TEST(queue_and_prefill_terms_divide_by_the_raw_rate) {
  Fixture f;
  FakeOracle src;
  src.rate["a"] = {32.0, 1.0};         // huge σ — optimism must NOT cheapen T
  src.gen = 64.0;                      // tokens_est = 64 ⇒ mean turn 2 s
  const MeasuredPolicy pol = measured(f, &src);

  Backend a = bare(1, "a", 100.0, 2);
  a.queued_hint = 2;                   // t_que = 2·(64/32)/2 = 2 s (raw rate!)
  const double raw = 64.0 / (64.0 / 32.0 + 2.0 * (64.0 / 32.0) / 2.0);
  CHECK_EQ(pol.score(a, req_of("S", t_at(0))), raw * std::exp(0.5 * 1.0));
}

TEST(anti_exile_flip_the_regrown_sigma_outruns_the_hot_truth) {
  Fixture f;
  FakeOracle src;
  src.tps["incumbent"][1] = 10.0;      // hot, honest, un-multiplied
  const MeasuredPolicy pol = measured(f, &src);

  Backend inc = bare(1, "incumbent", 100.0, 2);
  Backend ex = bare(2, "exiled", 100.0, 2);

  // Fresh posterior (σ small): the exiled box's true level is below the
  // incumbent and it LOSES — no free pass, the multiplier is σ-sized.
  src.rate["exiled"] = {9.0, 0.05};
  CHECK(pol.score(ex, req_of("S", t_at(0))) < pol.score(inc, req_of("S", t_at(0))));

  // Silence regrows σ (perf.md §3 process noise): at σ = 0.25 the uncapped
  // multiplier flips the decision — the exile wins and its win IS the probe.
  src.rate["exiled"] = {9.0, 0.25};    // 9·exp(0.125) ≈ 10.19 > 10.0
  CHECK(pol.score(ex, req_of("S", t_at(0))) > pol.score(inc, req_of("S", t_at(0))));
  CHECK(pol.score(ex, req_of("S", t_at(0))) > 10.0);

  // Sampled again (σ collapses): honesty resumes, the incumbent keeps traffic.
  src.rate["exiled"] = {9.0, 0.01};
  CHECK(pol.score(ex, req_of("S", t_at(0))) < pol.score(inc, req_of("S", t_at(0))));
}

TEST(filters_short_circuit_before_every_oracle_read) {
  Fixture f;
  FakeOracle src;
  src.tps["a"][1] = 4.0;
  src.rate["a"] = {40.0, 0.5};
  src.prefill["a"] = 1000.0;
  src.gen = 10.0;
  const MeasuredPolicy pol = measured(f, &src);

  Backend full = bare(1, "a", 100.0, 1);
  full.active = 1;
  CHECK_EQ(pol.score(full, req_of("S", t_at(0))), -1.0);
  CHECK_EQ(pol.score(bare(1, "a", 100.0, 2, HealthState::Unhealthy),
                     req_of("S", t_at(0))), -1.0);
  RouteRequest ex = req_of("S", t_at(0));
  ex.exclude = {1U};
  CHECK_EQ(pol.score(bare(1, "a", 100.0, 2), ex), -1.0);
  CHECK_EQ(src.calls, 0);  // no leaf reads bought on non-candidates
  CHECK(pol.score(bare(1, "a", 100.0, 2), req_of("S", t_at(0))) > 0.0);
  CHECK(src.calls > 0);    // and reads DO happen for real candidates
}

TEST(cache_tier_arithmetic_survives_the_measured_layer) {
  Fixture f;
  FakeOracle src;
  // The priced pair: hot bin AND hot prefill on the candidate — the cache
  // tier's escape fires exactly as at --tune=cache (warm_factor untouched,
  // and the bin's VERBATIM status means no optimism rides on it either).
  src.tps["a"][1] = 100.0;
  src.prefill["a"] = 1000.0;
  const MeasuredPolicy pol = measured(f, &src);

  const PromptDigest dig = digest_of_len(4000, 4);
  Backend a = bare(1, "a", 100.0, 4);
  a.warm_holder = std::string("OTHER");
  a.warm_since = t_at(0);

  // Hit lands ON a ⇒ arithmetic_covers ⇒ no 0.25 penalty (the ×4 escape),
  // prefill charge 928/4 ÷ 1000 into T, no optimism multiplier (hot bin).
  const RouteRequest hit = req_of("S", t_at(0), &dig, AffinityInfo{1U, 3, 3072});
  const double tokens = 128.0;  // cold gen
  const double t = tokens / 100.0 + (928.0 / 4.0) / 1000.0;
  CHECK_EQ(pol.score(a, hit), tokens / t);
  CHECK(pol.score(a, hit) > (tokens / t) * 0.25);  // escaped the penalty
  // A stranger's hit prices nobody: the penalty is verbatim AND the prefill
  // term honestly re-charges the FULL canonical length (no hit credit on a
  // non-affinity candidate — §7.1's load formula, cache doctrine kept).
  const RouteRequest stray = req_of("S", t_at(0), &dig, AffinityInfo{7U, 3, 3072});
  const double t_full = tokens / 100.0 + (4000.0 / 4.0) / 1000.0;
  CHECK_EQ(pol.score(a, stray), (tokens / t_full) * 0.25);
}

TEST(load_tier_formula_is_shared_verbatim) {
  // With rate_estimate answering NOTHING, MeasuredPolicy IS LoadPolicy —
  // exact doubles across the whole prefill/queue surface (the tps_for
  // factoring is behavior-free for every lower tier).
  Fixture f;
  FakeOracle src;
  src.tps["a"][1] = 64.0;
  src.prefill["a"] = 1000.0;
  src.gen = 64.0;
  const MeasuredPolicy pol = measured(f, &src);
  const LoadPolicy load{f.idx, f.opts, &src};

  const PromptDigest dig = digest_of_len(8000, 8);
  const RouteRequest hit = req_of("S", t_at(0), &dig, AffinityInfo{1U, 8, 4096});
  Backend a = bare(1, "a", 100.0, 2);
  a.queued_hint = 1;
  CHECK_EQ(pol.score(a, hit), load.score(a, hit));
  a.active = 4;  // cold k ⇒ cold prior path for both
  CHECK_EQ(pol.score(a, hit), load.score(a, hit));
}

TEST(price_source_names_the_branch_score_took) {
  // M7.1 audit (decision #40): the stamp's `via` is the score()'s OWN branch
  // chain re-walked, so it cannot claim a rate came from somewhere the score
  // did not read it.
  Fixture f;
  FakeOracle src;
  src.tps["a"][2] = 30.0;  // hot at k=2 only
  src.rate["b"] = {40.0, 0.2};
  const MeasuredPolicy pol = measured(f, &src);

  Backend a = bare(1, "a", 100.0, 4);
  CHECK_EQ(pol.price_source(a, 2), 1);  // hot bin answers
  CHECK_EQ(pol.price_source(a, 1), 3);  // no bin, no posterior: the prior

  Backend b = bare(2, "b", 1.0, 2);
  CHECK_EQ(pol.price_source(b, 1), 2);  // cold bin, trusted posterior
  src.rate["b"].trusted = false;        // the gate closes → the prior stands
  CHECK_EQ(pol.price_source(b, 1), 3);

  const MeasuredPolicy no_orc = measured(f, nullptr);
  CHECK_EQ(no_orc.price_source(a, 2), 3);  // no oracle ⇒ score ran the prior

  // Every tier below `measured` declines to explain itself: the stamps stay
  // empty and the records byte-frozen (the freeze as a policy default).
  StaticWeightPolicy st{f.idx, f.opts};
  LoadPolicy load{f.idx, f.opts, &src};
  CachePolicy cache{f.idx, f.opts, &src};
  for (const SelectionPolicy* p : {static_cast<const SelectionPolicy*>(&st),
                                   static_cast<const SelectionPolicy*>(&load),
                                   static_cast<const SelectionPolicy*>(&cache)})
    CHECK_EQ(p->price_source(b, 1), 0);

  // PURE like score(): asking is not a placement input. If a price_source read
  // moved a score, the audit would be steering and explaining nothing.
  src.rate["b"].trusted = true;
  const RouteRequest r = req_of("S", t_at(0));
  const double before = pol.score(b, r);
  (void)pol.price_source(b, 1);
  (void)pol.price_source(b, 2);
  CHECK_EQ(pol.score(b, r), before);
}

TEST_MAIN()

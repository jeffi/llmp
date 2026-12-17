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
//   * filters short-circuit before EVERY oracle read (score stays under L3);
//   * #41 (decision #41): t_pre = uncached/prefill_tps + prefill_floor at
//     THIS tier only — an unknown floor is bit-identical to pre-#41, the
//     §7.1 penalty is priced away only when the floor is known too, a full
//     hit is charged the floor, and the load|cache tiers never read it even
//     from an oracle that answers it.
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
// name → hot prefill tps; name → KNOWN prefill floor (#41: absent ⇒ answers
// false = "floor unknown", exactly the pre-#41 default surface); gen > 0 ⇒
// hot tokens_est. `calls` counts EVERY oracle read: filtered candidates must
// produce zero.
struct FakeOracle final : PlacementOracle {
  struct Rate {
    double tps = 0.0;
    double sigma = 0.0;
    bool trusted = true;
  };
  std::map<std::string, std::map<int, double>> tps;
  std::map<std::string, double> prefill;
  std::map<std::string, double> floor;  // #41: name → floor in seconds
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
  bool prefill_floor(std::string_view n, double& out) const override {
    ++calls;
    auto it = floor.find(std::string(n));
    if (it == floor.end()) return false;
    out = it->second;
    return true;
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

// MOVED GOLDEN — decision #41. Pre-#41 this was
// cache_tier_arithmetic_survives_the_measured_layer, pinning "prefill hot +
// hot bin + own hit ⇒ the §7.1 penalty drops" at the measured tier against
// an oracle that answered NOTHING about floors. #41 §4.4 prices the
// stay-warm/move trade away from the penalty only when the floor is known
// too — a half-known term is worse than an unknown one — so this floorless
// oracle now RETAINS the penalty. The prefill CHARGE itself is untouched:
// the pre-#41 double survives bit-identically below the ×0.25. The escape
// at this tier lives in measured_escape_needs_a_known_floor, and the gate
// reaches the bound-overflow door of covers too in
// measured_floor_gate_reaches_the_spill_door_too.
TEST(measured_escape_requires_a_known_floor) {
  Fixture f;
  FakeOracle src;
  src.tps["a"][1] = 100.0;
  src.prefill["a"] = 1000.0;  // hot RATE, unknown FLOOR: half-priced
  const MeasuredPolicy pol = measured(f, &src);
  const LoadPolicy load{f.idx, f.opts, &src};

  const PromptDigest dig = digest_of_len(4000, 4);
  Backend a = bare(1, "a", 100.0, 4);
  a.warm_holder = std::string("OTHER");
  a.warm_since = t_at(0);

  // Hit lands ON a, everything hot except the floor: covers false ⇒ the
  // value IS load's — the §7.1 penalty verbatim, on the pre-#41 double.
  const RouteRequest hit = req_of("S", t_at(0), &dig, AffinityInfo{1U, 3, 3072});
  const double t = 128.0 / 100.0 + (928.0 / 4.0) / 1000.0;  // the file's old pinned T
  CHECK_EQ(pol.score(a, hit), (128.0 / t) * 0.25);
  CHECK_EQ(pol.score(a, hit), load.score(a, hit));
  // A stranger's hit prices nobody — unchanged behavior: penalty verbatim
  // AND the prefill term honestly re-charges the FULL canonical length
  // (no hit credit on a non-affinity candidate — §7.1's load formula).
  const RouteRequest stray = req_of("S", t_at(0), &dig, AffinityInfo{7U, 3, 3072});
  const double t_full = 128.0 / 100.0 + (4000.0 / 4.0) / 1000.0;
  CHECK_EQ(pol.score(a, stray), (128.0 / t_full) * 0.25);
}

TEST(measured_floor_gate_reaches_the_spill_door_too) {
  // arithmetic_covers is ONE gate with two relationship doors (own hit,
  // bound-overflow spill). #41's floor condition rides the gate, so it
  // tightens BOTH doors at this tier — the spill doctrine itself is
  // untouched, it just now needs a priced floor like the hit door.
  Fixture f;
  FakeOracle src;
  src.tps["a"][1] = 100.0;
  src.prefill["a"] = 1000.0;
  const MeasuredPolicy pol = measured(f, &src);
  const LoadPolicy load{f.idx, f.opts, &src};

  const PromptDigest dig = digest_of_len(4000, 4);
  Backend a = bare(1, "a", 100.0, 4);
  a.warm_holder = std::string("OTHER");
  a.warm_since = t_at(0);
  RouteRequest spill = req_of("S", t_at(0), &dig, AffinityInfo{});
  spill.bound_overflow = true;

  // Floor unknown: the spill keeps the §7.1 penalty (== load's value).
  const double t = 128.0 / 100.0 + (4000.0 / 4.0) / 1000.0;
  CHECK_EQ(pol.score(a, spill), (128.0 / t) * 0.25);
  CHECK_EQ(pol.score(a, spill), load.score(a, spill));
  // Floor known: the spill escapes ON A FLOOR-CHARGED T — priced by #41's
  // arithmetic, still exactly the penalty removed and nothing else.
  src.floor["a"] = 0.0625;
  const double t_f = 128.0 / 100.0 + ((4000.0 / 4.0) / 1000.0 + 0.0625) + 0.0;
  CHECK_EQ(pol.score(a, spill), 128.0 / t_f);
}

TEST(measured_escape_needs_a_known_floor) {
  Fixture f;
  FakeOracle src;
  src.tps["a"][1] = 100.0;
  src.prefill["a"] = 1000.0;
  src.floor["a"] = 0.0625;  // the oracle answer #41 added
  const MeasuredPolicy pol = measured(f, &src);
  const CachePolicy cache{f.idx, f.opts, &src};  // never consults the floor

  const PromptDigest dig = digest_of_len(4000, 4);
  Backend a = bare(1, "a", 100.0, 4);
  a.warm_holder = std::string("OTHER");
  a.warm_since = t_at(0);
  Backend twin = a;
  twin.warm_holder.reset();  // same backend minus a reservation: factor 1.0
  const RouteRequest hit = req_of("S", t_at(0), &dig, AffinityInfo{1U, 3, 3072});

  // Floor KNOWN ⇒ covers true ⇒ the escape fires, and it is the penalty
  // removed and NOTHING else (decision #37's property survives #41): the
  // factor-free twin's exact score.
  CHECK_EQ(pol.score(a, hit), pol.score(twin, hit));
  // And T prices the real turn: decode + 928/4 prefill + the box's floor.
  const double t_pre = (928.0 / 4.0) / 1000.0 + 0.0625;  // the ops, in order
  CHECK_EQ(pol.score(a, hit), 128.0 / (128.0 / 100.0 + t_pre + 0.0));

  // The cache tier's answer is floor-INDEPENDENT — it never reads it: erase
  // the floor and cache's double is unmoved while the measured tier's escape
  // collapses to the §7.1 penalty (the moved golden above).
  const double cache_v = cache.score(a, hit);
  src.floor.erase("a");
  CHECK_EQ(cache.score(a, hit), cache_v);
  CHECK_EQ(pol.score(a, hit), cache_v * 0.25);  // cache's own T, penalty back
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

// #41 (decision #41, workplan-41 §4.4): t_pre = uncached/prefill_tps +
// prefill_floor, AT THE MEASURED TIER ONLY. Every double mirrors the ops
// score() runs, in the code's own association order (house pinning: replicate
// the arithmetic, demand bit-identity — never an epsilon).
TEST(prefill_floor_priced_at_the_measured_tier_only) {
  Fixture f;
  FakeOracle src;
  src.tps["a"][1] = 100.0;      // hot bin ⇒ no optimism rides on these
  src.prefill["a"] = 1024.0;    // tok/s
  src.floor["a"] = 0.0625;      // a KNOWN floor, seconds
  const MeasuredPolicy pol = measured(f, &src);
  const LoadPolicy load{f.idx, f.opts, &src};
  const CachePolicy cache{f.idx, f.opts, &src};

  const PromptDigest dig = digest_of_len(4096, 4);
  Backend a = bare(1, "a", 100.0, 4);

  // Partial hit (3072 of 4096 BYTES): 1024 bytes = 256 uncached tokens (§3
  // bytes÷4) ⇒ t_pre is 256/1024 + floor; T(b) is the turn's real price:
  // decode + prefill + floor.
  const RouteRequest hit = req_of("S", t_at(0), &dig, AffinityInfo{1U, 4, 3072});
  CHECK_EQ(pol.score(a, hit),
           128.0 / (128.0 / 100.0 + (256.0 / 1024.0 + 0.0625) + 0.0));
  // A FULL HIT charges the box's floor, not 0: uncached_tok == 0 is exactly
  // the turn pre-#41 charged ≈ 0 while cache lookup, batch admission and the
  // first token all ran — the decision's visible consequence.
  const RouteRequest full = req_of("S", t_at(0), &dig, AffinityInfo{1U, 4, 4096});
  CHECK_EQ(pol.score(a, full),
           128.0 / (128.0 / 100.0 + (0.0 / 1024.0 + 0.0625) + 0.0));
  // Same oracle, lower tiers: the hook defaults to 0.0 and `x + 0.0 == x`
  // (IEEE round-to-nearest ⇒ bit-exact), so an oracle that ANSWERS
  // prefill_floor must still leave load|cache on pre-#41 doubles. Even the
  // full-hit pure-rate shortcut survives: t_pre stays exactly +0.0.
  CHECK_EQ(load.score(a, hit), 128.0 / (128.0 / 100.0 + (256.0 / 1024.0) + 0.0));
  CHECK_EQ(load.score(a, full), 100.0);
  CHECK_EQ(cache.score(a, hit), load.score(a, hit));
  CHECK_EQ(cache.score(a, full), load.score(a, full));

  // Floor unknown again (erase the answer): the measured tier's doubles are
  // TODAY'S — the pre-#41 values — bit-identical, and the full-hit shortcut
  // comes back. Unknown floor adds no number and moves no branch.
  src.floor.erase("a");
  CHECK_EQ(pol.score(a, hit), load.score(a, hit));
  CHECK_EQ(pol.score(a, full), 100.0);
}

// The decision's visible consequence, pinned IN FLOOR UNITS. Derivation,
// from the ops LoadPolicy::score() runs (score = tokens ÷ T, MAX wins ⇒
// comparing T suffices; tokens_est: gen cold ⇒ 128 on both):
//   incumbent w holds the FULL hit (uncached 0), rival r re-prefills the
//   whole prompt (hit credit never touches a non-affinity candidate):
//     T_w = G/tps_w + (0/r + [w's floor, if known])
//     T_r = G/tps_r + (U/r + floor)              (r priced both terms)
//     r wins  ⇔  T_r < T_w
// With w's floor KNOWN both boxes pay F and it CANCELS: the rival must clear
// exactly the move's re-prefill cost U/r — charging the floor on every turn
// is honesty, not protection. With w's floor UNKNOWN the charge drops out of
// w's PRICE only — and the defense the conversation actually carries is then
// ONE FLOOR: the rival must beat the move cost by MORE than F to win, and
// must NOT win by less. That unknown-floor phase is exactly what the fleet
// runs until the S2 adapter forwards PerfModel::prefill_floor — so this test
// also pins what placement does TODAY at --tune=measured. The two phases'
// boundaries are one F apart, and the doubles below are exact binaries
// (0.0625 = 2⁻⁴; decode times are set by storing G/d, which round-trips —
// the floor-crossing rivals sit ≥ 0.03 s off the ties, far outside fp noise).
TEST(warm_rival_must_beat_the_incumbent_by_more_than_a_floor) {
  Fixture f;
  FakeOracle src;
  // G/tps_w = 2.0000 s; r re-prefills U = 4096/4 = 1024 tokens at 1024 tok/s
  // ⇒ move cost U/r = 1.0000 s; floor F = 0.0625 s on priced boxes.
  src.tps["w"][1] = 64.0;
  src.prefill["w"] = 1024.0;
  src.prefill["r"] = 1024.0;
  src.floor["w"] = 0.0625;
  src.floor["r"] = 0.0625;
  const MeasuredPolicy pol = measured(f, &src);
  const PromptDigest dig = digest_of_len(4096, 4);
  const RouteRequest hit_w =
      req_of("S", t_at(0), &dig, AffinityInfo{1U, 4, 4096});  // FULL hit on w
  const Backend w = bare(1, "w", 100.0, 4);
  Backend r = bare(2, "r", 100.0, 4);

  // ---- Phase A: both floors known. Tie: G/tps_r = 2.0000 − 1.0000 = 1.0000
  // s ⇒ tps 128.0, where T is exactly 2.0625 s for BOTH (exact binaries).
  src.tps["r"][1] = 128.0;  // G/tps_r = 1.0000 s ⇒ explicit tie; MAX law is a
  CHECK_EQ(pol.score(r, hit_w), pol.score(w, hit_w));      // strict >: equal
  CHECK(!(pol.score(r, hit_w) > pol.score(w, hit_w)));     // scores do NOT win
  src.tps["r"][1] = 128.0 / 1.03125;  // beats w by 1.03125 s: clears the move
  CHECK(!(pol.score(r, hit_w) > pol.score(w, hit_w)));     // cost by <F ⇒ loses
  src.tps["r"][1] = 128.0 / 0.96875;  // same 1.03125 s beat... (walked below)
  CHECK(pol.score(r, hit_w) > pol.score(w, hit_w));        // ...WINS once w is honestly priced
  const double t_w = 128.0 / 64.0 + (0.0 / 1024.0 + 0.0625) + 0.0;
  CHECK_EQ(pol.score(w, hit_w), 128.0 / t_w);  // w's honest price, floor on it

  // ---- Phase B: w's floor UNKNOWN (its rate gate is open, its floor gate is
  // not — this lane's fleet state). w's price drops to 2.0000 s and the tie
  // moves to G/tps_r = 2.0000 − 1.0000 − 0.0625 = 0.9375 s: the beat needs
  // MORE THAN ONE FLOOR past the move cost.
  src.floor.erase("w");
  src.tps["r"][1] = 128.0 / 0.96875;  // 1.03125 s beat = move cost + F/2:
  CHECK(!(pol.score(r, hit_w) > pol.score(w, hit_w)));     // less than a floor ⇒ NO win
  src.tps["r"][1] = 128.0 / 0.90625;  // 1.09375 s beat = move cost + F + F/2:
  CHECK(pol.score(r, hit_w) > pol.score(w, hit_w));        // more than a floor ⇒ wins
  // The phase A/B pair at decode 0.96875 is THE FLIP, and its width is
  // exactly F: knowing (pricing) the incumbent's floor removes a defense of
  // exactly one floor that its unknown floor was silently carrying.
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

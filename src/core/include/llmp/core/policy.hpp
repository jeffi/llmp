#pragma once
#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

#include <llmp/core/affinity.hpp>
#include <llmp/core/backend.hpp>
#include <llmp/core/router.hpp>
#include <llmp/util/options.hpp>

namespace llmp::core {

struct ScoredBackend { BackendId id; double score; };

// M6c (self-tuning.md §5, decision #35): read side of the speed tier. Core
// stays dependency-free — the APP adapts perf::PerfModel to this interface.
// Contract: measured_tps returns true ONLY for a hot (trustworthy) estimate
// of decode tps at k=1; cold/unknown MUST return false so §7.1 falls back to
// the static hint (cold stat ⇒ exact v0.1.1 formula, plan §5 invariant).
class MeasuredSpeedSource {
 public:
  virtual ~MeasuredSpeedSource() = default;
  virtual bool measured_tps(std::string_view backend_name, double& out) const = 0;
};

class SelectionPolicy {
 public:
  virtual ~SelectionPolicy() = default;
  // Affinity target if resolvable (nullptr = none). Default impl uses index.
  virtual BackendId affinity_target(const RouteRequest&) const = 0;
  // M6d: resolution WITH hit depth (load tier's prefill-cost input).
  // Default = affinity_target + depth 0 for policies that resolve shallower.
  virtual AffinityInfo affinity_info(const RouteRequest& req) const {
    return {affinity_target(req), 0, 0};
  }
  virtual double score(const Backend&, const RouteRequest&) const = 0;
      // §7.1 formula; returns -1.0 for "not a candidate"
  // M7.1 placement audit (decision #40): WHERE score() took the candidate's
  // rate at k_after — 0 = "this tier does not explain" (EVERY tier below
  // measured, so their stamps stay empty and their records byte-frozen),
  // 1 = hot bin, 2 = trusted posterior, 3 = cold prior. A pure read like
  // score() (core.md §2): it re-derives from the same oracle reads, mutates
  // nothing, and its answer can never feed back into placement.
  virtual int price_source(const Backend&, int /*k_after*/) const { return 0; }
  // M7 (llmp-spec §7.1 migration note, decision #39): the bound-session veto
  // seam. The Router calls it in the bound direct-admit branch under L3 after
  // stamping queued_hint, and admits to the returned id (re-validating health
  // and slots first); a different id is a migration — the binding follows
  // service like on a spill (§6.3 replace on the next bind). DEFAULT returns
  // `bound`: every tier below `measured` is behavior-identical. Non-const on
  // purpose — the measured tier keeps dwell/cooldown witnesses here, mutated
  // only under L3 — while score() stays pure by contract (core.md §2).
  virtual BackendId migration_target(const RouteRequest&,
                                     std::span<Backend* const>,
                                     BackendId bound) { return bound; }
};

class StaticWeightPolicy : public SelectionPolicy {
 public:
  StaticWeightPolicy(const AffinityIndex&, const util::Options&);
  BackendId affinity_target(const RouteRequest&) const override;
  AffinityInfo affinity_info(const RouteRequest&) const override;  // M6d
  double score(const Backend&, const RouteRequest&) const override;
  // NOTE(m0): spec shows "..." past the ctor; the two pure-virtual overrides
  // are the only remaining public surface named.
  // NOTE(M3): PRIVATE storage/helpers only — frozen public surface unchanged.
  // The index ref arrives const (frozen ctor) but resolve() is non-const
  // (frozen); its mutation is lock/LRU-internal only, so the pointer is held
  // mutable. affinity_target must NOT be consulted by score() (§7.1 purity:
  // a score() that consults affinity breaks the spill/re-decide paths).
  AffinityIndex* const affinity_;
  const util::Options& opts_;
  static bool excluded(const RouteRequest&, BackendId);

 protected:
  // The §7.1 "speed(b)" prior, factored out for TunedPolicy (M6c): the base
  // is the cfg.speed hint; the formula shape, warm penalty and tiebreaks
  // stay in score() — a subclass swaps ONLY the prior's value source.
  virtual double static_hint(const Backend& b) const { return b.cfg.speed; }
  // Shared §7.1 building blocks (M6d: LoadPolicy reuses the filter and the
  // warm-reservation multiplier verbatim — one source of truth). M6e: the
  // multiplier is virtual so the cache tier can replace the BINARY penalty
  // with arithmetic exactly where the arithmetic exists.
  static bool candidate_ok(const Backend&, const RouteRequest&);
  virtual double warm_factor(const Backend&, const RouteRequest&) const;
};

// speed tier (self-tuning.md §5): effective_speed = hot ? measured tps@1 :
// static hint; everything else is StaticWeightPolicy verbatim. score() runs
// under L3; measured_tps must be a short leaf read (L9 is the documented
// leaf lock — perf.md §4) and NEVER call back into core.
class TunedPolicy : public StaticWeightPolicy {
 public:
  TunedPolicy(const AffinityIndex&, const util::Options&,
              const MeasuredSpeedSource*);  // nullptr ⇒ identical to base

 private:
  double static_hint(const Backend&) const override;
  const MeasuredSpeedSource* src_;
};

// load tier inputs (self-tuning.md §5/§15, M6d): the hot-gated reads the
// predicted-time formula needs. All three MUST be hot-gated — false means
// "no trustworthy estimate", for which the policy substitutes documented
// priors. The app adapts perf::PerfModel; reads are short leaf reads (L9)
// under L3, never re-entering core.
// M7: rate_estimate is NOT pure-virtual — existing fakes and callers compile
// and behave unchanged (default false = "no posterior"; the measured tier
// then runs cache scoring verbatim, §7.1 doctrine).
struct RateEst {
  double tps = 0.0;         // posterior mean carried through the fitted
                            // concurrency ratio at k (perf.md §3, decision #39)
  double sigma_log = 0.0;   // posterior std of ln-rate — the policy turns it
                            // into optimism (exp(c·σ), §7.1 anti-exile); the
                            // estimate itself stays multiplier-free
};
class PlacementOracle {
 public:
  virtual ~PlacementOracle() = default;
  virtual bool tps_at(std::string_view backend, int k, double& out) const = 0;
  virtual bool prefill_tps(std::string_view backend, double& out) const = 0;
  virtual bool gen_tokens(double& out) const = 0;  // deployment-wide
  // M7 measured tier (llmp-spec §7.1): true ONLY under the trust gate
  // (n_eff ≥ 5 with the Schmitt band, last observation ≤ 300 s — perf.md §3).
  // Short leaf read (L9), same contract as tps_at.
  virtual bool rate_estimate(std::string_view backend, int k,
                             RateEst& out) const {
    (void)backend; (void)k; (void)out;
    return false;
  }
  // #41 measured tier (workplan-41 §4.3): the backend's per-turn prefill FLOOR
  // in seconds — the part of prompt_ms that is not proportional to the
  // uncached length (cache lookup, batch admission, first token). True ONLY
  // for a trustworthy fit (perf-side gate is SEPARATE from, and larger than,
  // the prefill_tps gate — a floor needs more evidence than a level, §4.2);
  // a NEGATIVE fit never answers true (clamped to 0 with fitted=false: a
  // negative floor would subsidise moving, §4.1). Short leaf read (L9), same
  // contract as tps_at. DEFAULT false = "floor unknown" — every existing fake
  // and lower tier compiles and behaves EXACTLY pre-#41.
  virtual bool prefill_floor(std::string_view backend, double& out_s) const {
    (void)backend; (void)out_s;
    return false;
  }
};

// load tier (llmp-spec §7.1, plan §15): score(b) = predicted effective
// THROUGHPUT = tokens_est ÷ predicted-completion-time(b), MAX wins (kernel
// law unchanged). Terms: decode at tps@k_after (hot) else prior speed/k;
// prefill of the UNCACHED prompt remainder (hit_bytes only for the affinity
// backend — other boxes honestly re-prefill everything) at hot prefill_tps
// else omitted; bound-FIFO wait ≈ queued·decode÷slots.
// ALL-COLD degenerates EXACTLY to §7.1: no prefill term, no queue term ⇒
// score = prior tps = speed/(active+1), bit-identical to StaticWeightPolicy
// — same ties, same tie-break chain (the doctrine, not an approximation).
// Warm penalty multiplies like §7.1. Cold-with-signals mixes honestly: cold
// candidates fall back per-candidate (the fallback IS a rate).
class LoadPolicy : public StaticWeightPolicy {
 public:
  LoadPolicy(const AffinityIndex&, const util::Options&, const PlacementOracle*);
  double score(const Backend&, const RouteRequest&) const override;

 protected:
  const PlacementOracle* oracle() const { return oracle_; }
  // M7: the tps(k|b) line of §7.1 factored out VERBATIM (hot bin else the
  // unclamped speed/k prior) so the measured tier overrides ONLY the
  // cold-bin rate source. Never returns ≤ 0 for a candidate.
  virtual double tps_for(const Backend&, int k_after) const;
  // #41 (decision #41): the per-turn floor added to t_pre inside the EXISTING
  // `prefill_hot && digest non-empty` block — so the workplan §4.4 rule holds
  // structurally: cold prefill rate ⇒ t_pre stays 0 AND no floor is charged
  // (a half-known term is worse than an unknown one). Default 0.0 keeps the
  // load|cache byte-freeze IEEE-exactly: `x + 0.0 == x` for every finite t_pre
  // (IEEE 754 round-to-nearest), and at a FULL HIT 0.0/pt + 0.0 stays exactly
  // +0.0, so score()'s `t_pre == 0.0` pure-rate shortcut still fires — the
  // lower tiers see NO floor EVER (the only override is MeasuredPolicy's).
  virtual double prefill_floor_s(const Backend&, const RouteRequest&) const {
    return 0.0;
  }

 private:
  const PlacementOracle* oracle_;
};

// cache tier (llmp-spec §7.1, self-tuning.md §17, decision #37): load's
// predicted-throughput scoring, with the BINARY warm penalty replaced by
// the arithmetic — the stay-warm cost is the congestion the request pays at
// tps@k_after, the move cost is the full-prefill charge non-holders already
// carry; both are in T(b). The binary ×warm_penalty is dropped for a
// candidate ONLY where that arithmetic actually exists for this request↔
// candidate pair: a digest to price prefill, hot prefill_tps and hot tps@
// k_after on the candidate, and a real cache relationship — either the
// request's chain hit lands on this very candidate (shared-prefix teams
// stop paying a stranger's reservation fee) or the candidate set is a
// bound-overflow spill (the request was pinned and evicted by capacity,
// not choosing sides). Anything unpriced keeps the §7.1 penalty VERBATIM —
// cold doctrine again: empty model ⇒ cache tier scores are LoadPolicy's,
// and load's all-cold equals StaticWeightPolicy's.
class CachePolicy : public LoadPolicy {
 public:
  using LoadPolicy::LoadPolicy;

 protected:
  // PROTECTED + VIRTUAL (#41, no behavior change at this tier): the measured
  // tier tightens WHERE the trade counts as priced (its floor must be known
  // too); CachePolicy's own answer — this function's body — is frozen.
  // True iff the stay-warm/move trade is priced for THIS pair (see above).
  virtual bool arithmetic_covers(const Backend&, const RouteRequest&) const;

 private:
  double warm_factor(const Backend&, const RouteRequest&) const override;
};

// Migration veto inputs (§7.1 migration note, decision #39) — the app passes
// the CLI values. margin <= 1.0 (or negative/inf garbage validate() let
// through as inert) disables the veto entirely.
struct MigrationConfig {
  double margin = 1.25;
  util::Duration dwell = std::chrono::seconds(45);
  util::Duration cooldown = std::chrono::seconds(600);
};

// measured tier (llmp-spec §7.1, decision #39): cache scoring with the Kalman
// posterior over each backend's solo rate filling COLD bins — a hot bin is
// still used VERBATIM (every lower-tier placement survives at `measured`), and
// a cold bin swaps the speed/k prior for the trusted posterior carried
// through the fitted concurrency ratio. A posterior-sourced candidate's score
// carries the anti-exile multiplier exp(0.5·σ_log): uncertainty itself bids,
// σ regrows with silence, so an exiled box eventually re-probes by winning
// (re-probing is structural, not a favor). An UNtrusted posterior answers
// nothing and the cold prior stands — so ALL-COLD is CachePolicy's (hence
// §7.1's) arithmetic bit-identically: the lower tiers' doctrine survives
// unamended. The multiplier lands on the SCORE, never the rate: queue and
// prefill terms must price real congestion, not optimism.
// #41 (decision #41) adds the prefill FLOOR at this tier only: a candidate's
// t_pre becomes `uncached/prefill_tps + prefill_floor` when the oracle knows
// the floor, and the §7.1 warm penalty is priced away only when the floor is
// known too — half-priced trades do not get to drop the penalty here.
// migration_target implements the bound-session veto: an alternative must
// beat the bound box by `margin` THROUGHOUT `dwell` (per-session witness,
// bounded LRU) and the session's last move must be older than `cooldown`.
class MeasuredPolicy : public CachePolicy {
 public:
  MeasuredPolicy(const AffinityIndex&, const util::Options&,
                 const PlacementOracle*, MigrationConfig);
  double score(const Backend&, const RouteRequest&) const override;
  // The audit stamp's `via` (decision #40): the same branch walk tps_for
  // takes, answering where the winner's k-priced rate CAME FROM. It re-reads
  // the oracle — L9 leaf reads, pure, never feeds placement; a score() that
  // stamped from hidden state would be the purity violation this avoids.
  int price_source(const Backend&, int k_after) const override;
  BackendId migration_target(const RouteRequest&, std::span<Backend* const>,
                             BackendId bound) override;

 private:
  double tps_for(const Backend&, int k_after) const override;
  // #41: the oracle's per-turn floor, when it is trustworthy (see
  // LoadPolicy::prefill_floor_s and PlacementOracle::prefill_floor for the
  // contracts). Unknown, absent, NEGATIVE or non-finite ⇒ 0.0 = this tier's
  // pre-#41 arithmetic — the same "gate closed ⇒ answer nothing" doctrine as
  // the rate; the fence lives here, not in the promise of every oracle.
  double prefill_floor_s(const Backend&, const RouteRequest&) const override;
  // #41: at the measured tier the penalty is priced away ONLY when the floor
  // is known as well as the rate (workplan-41 §4.4) — a half-known term is
  // worse than an unknown one, and "known" means the SAME usable number the
  // t_pre hook pays (one predicate, both doors). CachePolicy's instances are
  // untouched: the freeze lives in this override, not in the base.
  bool arithmetic_covers(const Backend&, const RouteRequest&) const override;

  // Dwell/cooldown witness per session, mutated ONLY under L3 (the Router
  // calls migration_target there — same lock as the admit it decides).
  struct Witness {
    BackendId better = 0;       // target the current dwell is measured against
    util::TimePoint since{};    // start of the sustained margin (valid iff
    util::TimePoint moved{};    // last completed veto — dwelling/ever_moved
    bool dwelling = false;      // flag the instants: the fake clock's t=0 is
    bool ever_moved = false;    // a REAL instant, so epoch can never mean "unset")
  };
  Witness& witness_locked(const std::string& session);  // inserts (cap below)

  MigrationConfig mig_;
  static constexpr size_t kWitnessCap = 1024;  // FIFO-evicted, like bindings
  std::unordered_map<std::string, Witness> witness_;
  std::deque<std::string> witness_order_;      // insertion order for eviction
};

}  // namespace llmp::core

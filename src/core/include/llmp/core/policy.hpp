#pragma once
#include <string_view>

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
class PlacementOracle {
 public:
  virtual ~PlacementOracle() = default;
  virtual bool tps_at(std::string_view backend, int k, double& out) const = 0;
  virtual bool prefill_tps(std::string_view backend, double& out) const = 0;
  virtual bool gen_tokens(double& out) const = 0;  // deployment-wide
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

 private:
  double warm_factor(const Backend&, const RouteRequest&) const override;
  // True iff the stay-warm/move trade is priced for THIS pair (see above).
  bool arithmetic_covers(const Backend&, const RouteRequest&) const;
};

}  // namespace llmp::core

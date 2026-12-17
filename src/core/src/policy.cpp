// StaticWeightPolicy — llmp-spec §7.1, verbatim:
//   candidates = { b healthy, active(b) < b.slots }
//   base(b)    = speed(b) / (active(b) + 1)   [speed(b) = static_hint(b),
//                 virtual for M6c's TunedPolicy; base impl = cfg.speed hint]
//   warm penalty → base *= warm_penalty
//   tie-break: fewer active → least recently used → cfg.name
// score() is pure math over the Backend snapshot + request (called under L3;
// pure by contract, core.md §2) and NEVER consults the affinity index.
#include <llmp/core/policy.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace llmp::core {

StaticWeightPolicy::StaticWeightPolicy(const AffinityIndex& affinity,
                                       const util::Options& opts)
    : affinity_(const_cast<AffinityIndex*>(&affinity)), opts_(opts) {}

bool StaticWeightPolicy::excluded(const RouteRequest& req, BackendId id) {
  return std::find(req.exclude.begin(), req.exclude.end(), id) !=
         req.exclude.end();
}

// Index resolution is non-const (touch-free, but the frozen signature says
// so); the mutable pointer carries it through the const method. Returns 0 —
// the BackendId "none" sentinel standing in for the frozen "nullptr = none"
// comment (policy.hpp NOTE(M3)) — when the digest resolves to nothing.
BackendId StaticWeightPolicy::affinity_target(const RouteRequest& req) const {
  return affinity_info(req).backend;
}

// One resolve serves both the binding target and (M6d) the hit-depth read.
AffinityInfo StaticWeightPolicy::affinity_info(const RouteRequest& req) const {
  if (!req.digest || req.digest->chain.empty()) return {};
  const auto hit = affinity_->resolve(*req.digest, req.now);
  if (!hit) return {};
  return {hit->backend, hit->depth, 0};  // hit_bytes is Router-annotated
}

// §7.1 candidate filter: healthy, slot-free, not retry-blacklisted.
bool StaticWeightPolicy::candidate_ok(const Backend& b,
                                      const RouteRequest& req) {
  if (!b.healthy()) return false;             // Unknown/Unhealthy: never (§7.4)
  if (b.active >= b.cfg.slots) return false;  // slot-full filter (§7.1)
  if (excluded(req, b.id)) return false;      // retry blacklist (§7.3): never a
                                              // candidate at decision OR wake
  return true;
}

// The §7.1 warm-reservation multiplier: 1.0, or warm_penalty while another
// session's reservation window is open. A backend whose cache belongs to
// another session and whose window (measured from the last admit AND release
// — the cache is complete when a request FINISHES, llmp-spec §7.1) is still
// open is penalized so it only wins when nothing better exists.
// cache_reserve == 0 disables the penalty entirely (core.md §2).
double StaticWeightPolicy::warm_factor(const Backend& b,
                                       const RouteRequest& req) const {
  if (!opts_.warm_penalty_enabled) return 1.0;
  if (!b.warm_holder.has_value() || b.warm_holder.value() == req.session.id)
    return 1.0;
  const bool in_window = opts_.cache_reserve.count() > 0 &&
                         req.now - b.warm_since <= opts_.cache_reserve;
  return in_window ? opts_.warm_penalty : 1.0;
}

double StaticWeightPolicy::score(const Backend& b, const RouteRequest& req) const {
  if (!candidate_ok(b, req)) return -1.0;
  const double s = static_hint(b) / static_cast<double>(b.active + 1);
  return s * warm_factor(b, req);
}

// ----------------------------------------------------------- TunedPolicy ----
TunedPolicy::TunedPolicy(const AffinityIndex& affinity, const util::Options& opts,
                         const MeasuredSpeedSource* src)
    : StaticWeightPolicy(affinity, opts), src_(src) {}

// The §7.1 prior, hot-swapped (decision #35): a hot k=1 measurement replaces
// the cfg.speed hint; cold/unknown/nonpositive falls back to the hint — the
// exact v0.1.1 formula (plan §5 invariant). The source read is a short leaf
// read under L3 (perf.md §4); no core re-entry.
double TunedPolicy::static_hint(const Backend& b) const {
  double m = 0.0;
  if (src_ != nullptr && src_->measured_tps(b.cfg.name, m) && m > 0.0)
    return m;
  return b.cfg.speed;
}

// ------------------------------------------------------------- LoadPolicy ----
namespace {
// Fallback tokens_est when the deployment has no generated-length history:
// a mid-conversation turn estimate (plan §15; the term only scales the
// decode side, so the value shifts the prefill/decode trade, never the
// all-cold equivalence — that path never reads it).
constexpr double kDefaultTokensEst = 128.0;
}  // namespace

LoadPolicy::LoadPolicy(const AffinityIndex& affinity, const util::Options& opts,
                       const PlacementOracle* oracle)
    : StaticWeightPolicy(affinity, opts), oracle_(oracle) {}

// §7.1's tps(k|b) line verbatim (M7 factoring — the measured tier swaps ONLY
// this source): a hot bin replaces the prior for exactly that k (per-bin
// congestion IS the curve); the cold fallback is the unclamped speed/k prior,
// the same division as §7.1 (bit-identical doctrine — do not "improve" it).
double LoadPolicy::tps_for(const Backend& b, int k_after) const {
  double tps = 0.0;
  if (oracle_ != nullptr && oracle_->tps_at(b.cfg.name, k_after, tps) &&
      tps > 0.0)
    return tps;
  return b.cfg.speed / static_cast<double>(k_after);
}

double LoadPolicy::score(const Backend& b, const RouteRequest& req) const {
  if (!candidate_ok(b, req)) return -1.0;  // §7.1 filters verbatim
  // Predicted completion time T, then score = tokens_est ÷ T (a rate — the
  // kernel's MAX law and the §7.1 tie-break chain are untouched).
  const int k = b.active + 1;  // k_after: this request would be stream #k
  const double tps = tps_for(b, k);
  double tokens_est = kDefaultTokensEst;
  if (oracle_ != nullptr) {
    double g = 0.0;
    if (oracle_->gen_tokens(g) && g > 0.0) tokens_est = g;
  }
  // Prefill of the UNCACHED remainder — honest per candidate: only the
  // affinity backend (hit stamped by the Router, §7.1) may subtract bytes.
  double t_pre = 0.0;
  double pt = 0.0;
  const bool prefill_hot =
      oracle_ != nullptr && oracle_->prefill_tps(b.cfg.name, pt) && pt > 0.0;
  if (prefill_hot && req.digest != nullptr && !req.digest->canonical.empty()) {
    const size_t hb =
        (req.affinity.backend == b.id) ? req.affinity.hit_bytes : 0;
    const size_t len = req.digest->canonical.size();
    const double uncached_tok =
        static_cast<double>(len > hb ? len - hb : 0) / 4.0;  // §3 bytes÷4
    // #41 (decision #41): the box's per-turn floor rides on t_pre — the hook
    // is 0.0 below the measured tier, so `x + 0.0 == x` keeps this tier's
    // doubles EXACT (IEEE round-to-nearest). Charged even at uncached_tok == 0:
    // a FULL HIT still spends the box's floor (cache lookup, batch admission,
    // first token), and pre-#41 charged it 0 — the error that made staying
    // warm look free and moving look dearer than it is. The visible
    // consequence, pinned by tests/core/test_measured_policy: a warm box keeps
    // its conversation unless a rival beats it by more than one floor.
    t_pre = uncached_tok / pt + prefill_floor_s(b, req);
  }
  // Bound-FIFO wait: each queued ticket ahead occupies a slot for roughly a
  // mean turn; slots drain them concurrently (v1 approximation, plan §15).
  double t_que = 0.0;
  if (b.queued_hint > 0)
    t_que = static_cast<double>(b.queued_hint) * (tokens_est / tps) /
            static_cast<double>(b.cfg.slots > 0 ? b.cfg.slots : 1);

  // No extra terms ⇒ pure rate swap: cold ⇒ speed/k × warm_factor — the
  // EXACT §7.1 value, same ops, same ties (all-cold doctrine); hot ⇒ the
  // measured per-stream rate (per-stream tps@k already prices congestion).
  const double rate = (t_pre == 0.0 && t_que == 0.0)
                          ? tps
                          : tokens_est / (tokens_est / tps + t_pre + t_que);
  return rate * warm_factor(b, req);
}

// ------------------------------------------------------------- CachePolicy ----
// The trade is priced for THIS request↔candidate pair only when every term
// that replaces the penalty is measured and a real cache relationship
// exists (header comment; self-tuning.md §17). Per-candidate on purpose:
// one unmeasured box keeps the §7.1 penalty, its measured neighbour may not.
bool CachePolicy::arithmetic_covers(const Backend& b,
                                    const RouteRequest& req) const {
  if (oracle() == nullptr || req.digest == nullptr ||
      req.digest->canonical.empty())
    return false;  // no prefill to price ⇒ nothing replaced the penalty
  double pt = 0.0;
  if (!oracle()->prefill_tps(b.cfg.name, pt) || pt <= 0.0) return false;
  double t = 0.0;
  if (!oracle()->tps_at(b.cfg.name, b.active + 1, t) || t <= 0.0)
    return false;  // the stay-warm congestion is unmeasured
  const bool own_hit =
      req.affinity.backend == b.id && req.affinity.hit_depth > 0;
  return own_hit || req.bound_overflow;
}

double CachePolicy::warm_factor(const Backend& b, const RouteRequest& req) const {
  if (arithmetic_covers(b, req)) return 1.0;
  return StaticWeightPolicy::warm_factor(b, req);  // §7.1 penalty verbatim
}

// ---------------------------------------------------------- MeasuredPolicy ----
namespace {
// Anti-exile constant (§7.1, decision #39): score *= exp(C·σ_log) on
// posterior-sourced candidates. UNCAPPED on purpose — σ regrows with silence
// (perf.md §3 process noise), so any exiled box's multiplier eventually wins
// and the win is itself the re-probe. 0.5 keeps a fully-ignorant prior's bias
// at exp(0.5·ln 2) = √2, a factor no plausible σ exceeds before samples land.
constexpr double kOptimismC = 0.5;

// #41 (decision #41, QA-lane fence): a floor is KNOWN only when the oracle
// answers with a USABLE number — finite and non-negative. The estimator can
// only answer with such a number (§4.1 denies a negative fit and gates
// finiteness), but PlacementOracle is an interface, and the raw `true` it
// returns is not a value check: +inf ≥ 0.0 sailed through the old hook as
// "yes" (t_pre = inf bills a box an infinite turn — score exactly 0 —
// instead of the pre-#41 arithmetic this hook's own comment promised), and
// arithmetic_covers consulted the YES without ever looking at the number:
// an oracle answering −5.0 or NaN removed the §7.1 warm penalty while
// charging no floor — the subsidy of moving that a negative fit must never
// buy (§4.1), and a half-known term counting as measured (§4.4) in one
// door only. Both doors of the #41 gate now ride this ONE predicate.
bool floor_known(const PlacementOracle& oracle, std::string_view name,
                 double& out_s) {
  double fl = 0.0;
  if (!oracle.prefill_floor(name, fl) || !std::isfinite(fl) || fl < 0.0)
    return false;
  out_s = fl;
  return true;
}
}  // namespace

MeasuredPolicy::MeasuredPolicy(const AffinityIndex& affinity,
                               const util::Options& opts,
                               const PlacementOracle* oracle,
                               MigrationConfig mig)
    : CachePolicy(affinity, opts, oracle), mig_(mig) {}

// The §7.1 read order, tier-wide: a HOT bin wins verbatim (test_tune_load's
// pinned placements survive at `measured`); else the trusted posterior,
// carried through the fitted curve ratio by the oracle itself; else the
// unclamped speed/k cold prior — which is exactly what an UNtrusted
// posterior means (gate closed ⇒ answer nothing, doctrine intact).
double MeasuredPolicy::tps_for(const Backend& b, int k_after) const {
  double t = 0.0;
  if (oracle() != nullptr && oracle()->tps_at(b.cfg.name, k_after, t) && t > 0.0)
    return t;
  RateEst r;
  if (oracle() != nullptr && oracle()->rate_estimate(b.cfg.name, k_after, r) &&
      r.tps > 0.0)
    return r.tps;
  return b.cfg.speed / static_cast<double>(k_after);
}

// #41: the floor joins t_pre ONLY when the oracle vouches for a USABLE
// number (floor_known: finite, ≥ 0). "Negative answers cannot reach this —
// the estimator clamps" was the old comment, and it was the FENCE'S JOB to
// make that belief unnecessary, not a reason to skip checking: +inf passed
// `>= 0.0` and billed an infinite turn. A non-finite or negative answer now
// means 0.0 — pre-#41 arithmetic, exactly as this hook has always claimed.
// "Prefill rate cold ⇒ no floor either" needs no code here: LoadPolicy
// calls this hook only inside its prefill_hot block.
double MeasuredPolicy::prefill_floor_s(const Backend& b,
                                       const RouteRequest&) const {
  double fl = 0.0;
  if (oracle() != nullptr && floor_known(*oracle(), b.cfg.name, fl)) return fl;
  return 0.0;
}

// #41: the measured tier prices the stay-warm/move trade away from the §7.1
// penalty only when BOTH halves of the trade are measured — CachePolicy's
// conditions AND a USABLE floor (floor_known, the same predicate the t_pre
// hook pays: a YES carrying −5.0 or NaN is not a measured term, it is a
// bug elsewhere, and this door must not spend the reservation on it).
// Unknown or unusable floor ⇒ the penalty stays VERBATIM at this tier even
// when rate and prefill are hot: a half-known term is worse than an unknown
// one (workplan-41 §4.4). No null-oracle guard needed: the base returns
// true only after checking oracle() != nullptr, and `&&` short-circuits
// otherwise. CachePolicy instances never reach this override — the cache
// tier's covers answer is frozen.
bool MeasuredPolicy::arithmetic_covers(const Backend& b,
                                       const RouteRequest& req) const {
  double fl = 0.0;
  return CachePolicy::arithmetic_covers(b, req) &&
         floor_known(*oracle(), b.cfg.name, fl);
}

// Cache arithmetic untouched below the multiplier; the multiplier applies
// ONLY to candidates whose rate this tier sourced from the posterior. Rate
// first, optimism second: T(b)'s queue and prefill terms divide by the REAL
// estimated rate — optimism must never make a congested queue look cheap.
double MeasuredPolicy::score(const Backend& b, const RouteRequest& req) const {
  const double s = CachePolicy::score(b, req);
  if (s < 0.0 || oracle() == nullptr) return s;
  const int k = b.active + 1;
  double t = 0.0;
  if (oracle()->tps_at(b.cfg.name, k, t) && t > 0.0) return s;  // hot bin: none
  RateEst r;
  if (!oracle()->rate_estimate(b.cfg.name, k, r) || r.tps <= 0.0) return s;
  return s * std::exp(kOptimismC * r.sigma_log);
}

// The stamp's `via`: re-walk tps_for's branch chain (hot bin → belief → cold
// prior) so the audit names the rate's SOURCE without the score path ever
// writing state (purity, core.md §2). The oracle reads repeat within one
// decision — L9 leaf reads at the same instant under the same L3 return the
// same answers this decision just got; placement never consults the result.
int MeasuredPolicy::price_source(const Backend& b, int k_after) const {
  if (oracle() == nullptr) return 3;  // no oracle ⇒ score() ran the prior
  double t = 0.0;
  if (oracle()->tps_at(b.cfg.name, k_after, t) && t > 0.0) return 1;
  RateEst r;
  if (oracle()->rate_estimate(b.cfg.name, k_after, r) && r.tps > 0.0) return 2;
  return 3;
}

// Insert-or-touch with FIFO eviction at kWitnessCap sessions (the bindings
// cap's shape; the witness table is advisory, so evicting the oldest is a
// lost dwell streak, never an incorrect admit). Caller holds L3 (Router).
MeasuredPolicy::Witness& MeasuredPolicy::witness_locked(
    const std::string& session) {
  auto it = witness_.find(session);
  if (it != witness_.end()) return it->second;
  if (witness_.size() >= kWitnessCap) {
    witness_.erase(witness_order_.front());
    witness_order_.pop_front();
  }
  witness_order_.push_back(session);
  return witness_[session];
}

// The bound-session veto (§7.1 migration note, decision #39). Called under
// L3 with queued_hint stamped (the Router owns that projection); scoring is
// the tier's own arithmetic, so the margin is measured in the SAME numbers
// that decide unbound placement — a migration is simply "this request would
// score margin× better elsewhere, sustained".
BackendId MeasuredPolicy::migration_target(const RouteRequest& req,
                                           std::span<Backend* const> backends,
                                           BackendId bound) {
  if (!(mig_.margin > 1.0)) return bound;  // documented off switch (also
                                           // swallows NaN via the inverted
                                           // test — inert is the contract)
  double s_bound = -1.0;
  BackendId best = 0;
  double s_best = -1.0;
  for (Backend* b : backends) {
    if (b->id == bound) {
      s_bound = score(*b, req);  // the bound box is scored like any
      continue;                  // candidate: warm-for-self ⇒ no penalty,
    }                            // non-holders honestly carry the prefill.
    const double s = score(*b, req);
    if (s < 0.0) continue;       // not a candidate (filters verbatim)
    if (s > s_best) { s_best = s; best = b->id; }
  }
  Witness& w = witness_locked(std::string(req.session.id));
  if (best == 0 || !(s_bound > 0.0) || !(s_best >= mig_.margin * s_bound)) {
    w.better = 0;  // margin broke (or nothing beat it): dwell restarts fresh
    w.since = util::TimePoint{};
    return bound;
  }
  // A different target restarts the dwell: "sustained" means sustained
  // AGAINST the box we would actually move to. (Flags, not epoch sentinels:
  // a fake-clock test's t=0 is a real instant, never "unset".)
  if (!w.dwelling || w.better != best) {
    w.better = best;
    w.since = req.now;
    w.dwelling = true;
  }
  if (req.now - w.since < mig_.dwell) return bound;  // margin not sustained
  if (w.ever_moved && req.now - w.moved < mig_.cooldown)
    return bound;  // cooling: the dwell KEEPS accruing while the last move
  w.moved = req.now;  // proves itself — the earliest next move is the first
  w.ever_moved = true;  // instant BOTH gates hold (max, not a sum)
  w.better = 0;
  w.dwelling = false;
  return best;
}

}  // namespace llmp::core

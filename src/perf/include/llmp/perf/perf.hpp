#pragma once
// perf module — self-tuning performance model (llmp-spec §5.6, modules/perf.md).
// Pure logic: no I/O, no clock reads (`now` injected per call, 00-infra §1.1).
// ONE mutex like AffinityIndex: ingest() arrives from worker threads via the
// status fan-out, snapshot from the /stats handler and ticker; short critical
// sections, never calls out while holding the lock.
// NOT golden-pinned (decision #30): EWMA output is internal routing state.
// Determinism contract: identical input sequence + identical timestamps
// produce identical output on a platform.
#include <llmp/json/json.hpp>
#include <llmp/util/time.hpp>

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace llmp::perf {

// One completed-request observation (fields extend EvRequestDone, §status C8;
// -1 = upstream did not report the timing key).
struct Sample {
  double ttft_ms = 0.0;
  double tps = 0.0;              // decode tokens/s (upstream-reported preferred,
                                 // llmp-computed fallback — pipeline C7c)
  int64_t tokens = 0;            // completion tokens
  int64_t prompt_n = -1;         // tokens actually prefilled THIS turn
  double prompt_ms = 0.0;
  int64_t cache_n = -1;          // tokens served from the upstream KV cache
  int k_admit = 0;               // backend active count right after admit (incl. self)
  int k_end = 0;                 // active count at completion
};

class PerfModel {
 public:
  struct Config {
    double half_life_s      = 600.0;  // slow EWMA: the estimate
    double fast_half_life_s = 60.0;   // fast EWMA: drift witness
    uint64_t min_samples    = 20;     // hot gate (fallback rule, decision #30)
    int64_t min_stream_tokens = 20;   // noise gate for tps binning
    double drift_ratio      = 2.0;    // fast/slow divergence threshold
    int max_bins            = 8;      // concurrency bins are 1..max_bins
    // M7: the measured submodel is OFF by default (§7.1, decision #39): the
    // lower tiers stay byte-frozen — no O1 fusion, no `measured` snapshot
    // key, no posterior to read. The APP sets this exactly at
    // --tune=measured; every measured entry point is a no-op without it.
    bool measured           = false;
  };

  struct Ewma {
    double slow = 0.0, fast = 0.0;
    uint64_t samples = 0;
    util::TimePoint last{};
    void update(double v, util::TimePoint now, const Config& c);
    bool hot(uint64_t min_samples) const { return samples >= min_samples; }
  };

  struct BackendPerf {
    std::string name;
    std::vector<Ewma> tps_by_k;  // index 1..max_bins (index 0 unused)
    Ewma prefill;                // value: prefilled tokens/s
    Ewma cache_hit;              // value: cache_n / (prompt_n + cache_n)
    Ewma ttft;                   // value: TTFT ms (unbinned, informational)
    uint64_t requests = 0;
    util::TimePoint last_update{};  // drives snapshot age_s (M6b persistence)
  };

  PerfModel() : PerfModel(Config{}) {}  // clang #21401 workaround: a `= {}`
  explicit PerfModel(Config cfg);       // default arg trips Config's NSDMIs

  // Called from the request-completion path (worker threads; short lock).
  void ingest(const std::string& backend, const Sample& s, util::TimePoint now);

  // Hot-gated read (M6c+ consumers MUST fall back when this returns false).
  bool tps_at(const std::string& backend, int k, double& out) const;

  // Drift witness for alert wiring (perf.md §3, M6c): same rule the snapshot
  // reports per backend — a HOT tps bin whose fast EWMA diverges from slow
  // by drift_ratio. A REPORT, never a reset. Unknown backend ⇒ false.
  bool drift_suspect(const std::string& backend) const;

  // Load-tier reads (M6d, self-tuning.md §5): hot-gated exactly like tps_at —
  // callers MUST fall back when false. gen_tokens is the deployment-wide
  // average generated length (tokens_est input; per-backend means would let
  // history asymmetries skew same-request comparisons).
  bool prefill_tps(const std::string& backend, double& out) const;
  bool gen_tokens(double& out) const;

  // ---------------- measured tier (M7, llmp-spec §7.1/§5.6, decision #39) ----
  // Per backend a scalar Kalman belief over mu = ln(solo tps): the bins stay
  // the placement truth where hot; the posterior fills the cold spots
  // (core::PlacementOracle::rate_estimate). All inputs arrive from the app
  // with the clock injected like everything else here.

  // Operator facts (boot / backend set): speed= hint seeds the level prior
  // N(ln speed, (ln 2)²), slots the curve knot. Field update only — NEVER
  // clobbers an existing posterior, so wiring order (load_json first or
  // hints first) does not matter.
  void set_measured_hint(const std::string& backend, double speed,
                         const std::string& pool_class, int slots);
  // Class assignment: members pool the FITTED concurrency curve (shape);
  // pool_level (an explicit class=) additionally centers a newcomer's LEVEL
  // prior on the class mean — a /props fingerprint match pools shape only.
  void set_measured_class(const std::string& backend,
                          const std::string& pool_class, bool pool_level);
  // k̄ integrator for O2 (llmp's own concurrency accounting, not the vendor's):
  // one push per app tick from the Router gauge.
  void observe_activity(const std::string& backend, int active,
                        util::TimePoint now);
  // Vendor scoreboard totals (/metrics decode counters, cumulative — the
  // counters accumulate PER-SLOT seconds, so a moved read's Δoutput ÷ Δdecode
  // IS a per-slot decode rate). Only a MOVED read samples: the rate inverts
  // to solo through the curve ratio at the integrated k̄ (k̄ < 1 means the
  // gauge never saw activity: DISCARD, never guess); a counter DECREASE is a
  // backend restart — baseline reset, never a negative sample. The app holds
  // pushes while a probe is in flight (the probe decodes at a k̄ excluding it).
  void observe_scoreboard(const std::string& backend, int64_t output_tokens,
                          double decode_ms, util::TimePoint now);
  // The placement read (core::PlacementOracle::rate_estimate): posterior mean
  // carried through the fitted concurrency ratio at k, and the posterior std
  // of ln-rate PROJECTED to `now` (reads stay pure — silence regrows σ and
  // the read sees it; the core anti-exile multiplier rides it). True only
  // while the trust gate is open: n_eff = (ln 2)²/s2 ≥ 5 (Schmitt: a trusted
  // estimate holds to 3) with the last observation ≤ 300 s (perf.md §3).
  bool measured_rate(const std::string& backend, int k, util::TimePoint now,
                     double& tps, double& sigma_log) const;

  // /stats "perf" section + M6b persistence source (perf.md §4). Includes
  // per-backend age_s (seconds since last_update) so load_json round-trips.
  json::Value snapshot_json(util::TimePoint now) const;
  // Seeds SLOW only (fast = slow so drift never false-fires before fresh
  // traffic distinguishes them); age-discounts sample weights by half-life;
  // entries older than max_age ignored. CONTRACT: call on a FRESH model —
  // malformed input returns false after possibly partial mutation, and the
  // M6b caller discards the model on false (cold start).
  bool load_json(const json::Value& v, util::TimePoint now, util::Duration max_age);

 private:
  // Measured submodel state per backend (perf.md §3; ONE lock with the rest).
  struct Measured {
    // Operator facts (set_measured_hint/class; survive load, never fused).
    double speed = 1.0;
    int slots = 1;                // curve knot
    std::string cls;              // pooling tag; "" = alone
    bool pool_level = false;      // explicit class= also pools the level prior
    // The belief. has_mu false ⇒ nothing observed: prior materializes at the
    // first fuse (hint, or class level mean when pool_level).
    bool has_mu = false;
    double mu = 0.0, s2 = 0.0;    // s2 pre-seed unused until seeded
    util::TimePoint last_obs{};   // last fused observation (O1 or O2)
    bool trusted_once = false;    // Schmitt latch (set on WRITES; reads pure)
    // O2 machinery: scoreboard baseline + the k̄ integrator. (Flags not
    // epoch sentinels: a fake clock's t=0 is a real instant.)
    bool sb_seen = false;
    int64_t sb_out = 0;
    double sb_dec_ms = 0.0;
    bool act_seen = false;
    int act_last = 0;
    util::TimePoint act_since{};
    double kbar_num = 0.0, kbar_den = 0.0;  // Σ active·dt since last read
  };

  struct State {
    BackendPerf bp;
    Measured md;
  };

  // Piecewise power-law concurrency ratio r(k) (knot at the backend's
  // slots=): k^-α1 up to the knot, continuous s^-α1·(k/s)^-α2 beyond. The
  // fit pools the HOT bins of every class member, level-normalized; no fit
  // anywhere ⇒ r(k) = 1/k, the §7.1 cold prior itself.
  struct Curve {
    double a1 = 1.0, a2 = 1.0;
    double knot = 1.0;  // the backend's slots= (≥ 1)
    bool fitted = false;
  };
  Curve curve_locked(const State& self) const;  // mtx_ held

  // Every states_ creator goes through HERE: tps_at indexes tps_by_k after
  // a cfg_.max_bins RANGE guard, not a size check — a State created without
  // its bins sized is a null-vector read on the FIRST scored request.
  // (The crash the measured-tier fleet's first request produced: startup
  // hints created bin-less States.)
  State& state_locked(const std::string& backend);  // mtx_ held
  static double ratio_at(const Curve& c, double k);  // continuous in k ≥ 1
  // One Kalman update (z = ln solo-rate observation, r = its variance):
  // random-walk prediction to `now`, lazy prior seeding, then fusion.
  void fuse_locked(State& st, double z, double r, util::TimePoint now);
  // The trust gate projected to `now` (never mutates): sigma_out receives
  // the projected posterior std of ln-rate.
  bool trust_locked(const Measured& md, util::TimePoint now,
                    double* sigma_out) const;

  Config cfg_;
  mutable std::mutex mtx_;
  std::unordered_map<std::string, State> states_;  // guarded by mtx_
  // Deployment-wide average generated length (M6d tokens_est input). GLOBAL
  // on purpose: a per-backend mean would skew same-request comparisons.
  Ewma gen_tokens_;  // guarded by mtx_
};

}  // namespace llmp::perf

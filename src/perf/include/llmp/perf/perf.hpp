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
#include <deque>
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
  // M7.1 audit (decision #40): the provenance marker — an idle rate probe
  // ingests a synthesized Sample (it never enters the Pipeline), and the
  // evidence ledger credits probes separately: a belief a box TOLD llmp on
  // request and a belief llmp MEASURED by asking are different witnesses.
  bool probe = false;
};

class PerfModel {
 public:
  struct Config {
    double half_life_s      = 600.0;  // slow EWMA: the estimate
    double fast_half_life_s = 60.0;   // fast EWMA: drift witness
    uint64_t min_samples    = 20;     // hot gate (fallback rule, decision #30)
    // #41 prefill-fit gates: a SLOPE needs more evidence than a LEVEL, and
    // the intercept (a floor that enters a score) more than either. 0 at
    // construction derives the ladder 2× min_samples / 2× min_samples_prefill
    // (the constructor normalises; an explicit value is never overwritten).
    uint64_t min_samples_prefill = 0; // fitted gate for the prefill fit
    uint64_t min_samples_floor   = 0; // prefill_floor read: gated harder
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
    // M7.1 audit (decision #40, measured tier only): the evidence BEHIND each
    // bin — mean completion length the bin's samples ran. Request size is not
    // a pricing input (decode tok/s is a concurrency question, not a length
    // one); it is an EVIDENCE-quality question, and this is where showing it
    // belongs: "the k=2 estimate rests on 3 samples averaging 40 tokens" is a
    // statement about how much to trust the bar. Sized with tps_by_k; written
    // only when Config::measured (the freeze).
    std::vector<double> len_sum;
    std::vector<uint64_t> len_n;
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
  // prefill_tps is the RATIO EWMA below Config::measured (byte-freeze) and
  // the fitted rate 1000/slope at the measured tier (#41: the ungated ratio
  // converges on the workload's prompt-length mix, not the box's prefill
  // speed — prompt_ms carries a per-turn floor). NO ratio fallback at
  // measured: an unfitted (or degenerate: zero-variance x, negative floor)
  // fit answers false, never the number the defect taught us to distrust.
  bool prefill_tps(const std::string& backend, double& out) const;
  // #41 floor read (measured tier only — false below it): the fitted
  // intercept in SECONDS, the per-turn cost a full cache hit still pays.
  // Gated HARDER than the rate (n ≥ min_samples_floor: a floor a score
  // charges needs more evidence than a rate it divides by). Degenerate fit
  // ⇒ false; the caller's fallback is "no floor known", never a guess.
  bool prefill_floor(const std::string& backend, double& out_s) const;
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

  // ---- M7.1 tuning audit (llmp-spec §5.3 `perf.tuning`, decision #40) --------
  // The tuning's OWN ledger: where placement rates came from, how often the
  // measurements overrule the naive policies, what the beliefs predicted vs
  // what arrived (Kalman INNOVATIONS — the prediction error at every fusion,
  // free at the fuse points), and what an alternative policy WOULD have
  // earned (a QUOTE in the same scores that decided — the usd_priced
  // doctrine, llmp-spec §5.3 — never an invoice for a road not taken).
  // All entry points no-op below Config::measured (the tier freeze); all
  // arrive from the app's status tap on worker threads (short lock, L9).

  // One stamped placement (EvRequestStart's tune facts, PerfTap-forwarded).
  struct TunePlacement {
    std::string backend;          // the box chosen
    std::string via;              // "hot" | "belief" | "prior"
    bool div_hint = false;        // static-hint argmax differed
    bool div_rr = false;          // round-robin pick differed
    double price = 0.0;           // winner's score (predicted tok/s)
    double alt_hint = 0.0;        // hint policy's box, same scoring (0 = none)
    double alt_rr = 0.0;          // rr policy's box, same scoring (0 = none)
  };
  void note_tune_placement(const std::string& session, const TunePlacement&,
                           util::TimePoint now);
  // The request that placement chose actually finished: its tokens price the
  // alternative worlds (quote accumulation). Non-matching sessions (aborts,
  // stale stashes, unpriced placements) silently no-op.
  void note_tune_done_quote(const std::string& session,
                            const std::string& backend, uint64_t tokens);
  // One completed migration (PerfTap-forwarded from the migrate event).
  void note_tune_migrated();
  // Transitions the ticker drains every tick and turns into `trust`/`fit`
  // events: a belief crossing the trust gate, a curve fit appearing or
  // shifting materially (>0.25 total slope). Edge-triggered by stored
  // mirrors — reading /stats never consumes a transition.
  struct TuneNote {
    const char* kind;             // "trust" | "fit"
    std::string backend;
    double v1 = 0.0, v2 = 0.0;    // trust: n_eff · fit: a1, a2
    bool b = false;               // trust: now trusted · fit: now fitted
  };
  std::vector<TuneNote> drain_tune_notes(util::TimePoint now);

  // /stats "perf" section + M6b persistence source (perf.md §4). Includes
  // per-backend age_s (seconds since last_update) so load_json round-trips.
  json::Value snapshot_json(util::TimePoint now) const;
  // Seeds SLOW only (fast = slow so drift never false-fires before fresh
  // traffic distinguishes them); age-discounts sample weights by half-life;
  // entries older than max_age ignored. #41: at the measured tier the fit's
  // five sufficient statistics seed too (ADDITIVE `prefill` keys — `ver`
  // stays 1, unknown keys ignored both ways, the M6b interop contract), the
  // same 0.5^(age/half_life) discount the rows get applied to every sum.
  // CONTRACT: call on a FRESH model —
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
    // M7.1 audit (decision #40): evidence PROVENANCE, REJECTED evidence, and
    // the innovation record the calibration reads. Every field counts
    // observations, never placement — placement counters are fleet-level
    // (Tuning below). Counters saturate nowhere; they are ledger numbers.
    struct Audit {
      uint64_t src_client = 0;      // fusions from client completions (O1)
      uint64_t src_probe = 0;       // fusions from idle probes (O1, asked)
      uint64_t src_scoreboard = 0;  // fusions from vendor deltas (O2)
      uint64_t rej_noise = 0;       // below min_stream_tokens: never a bin
      uint64_t rej_kbar = 0;        // O2 tokens with k̄ < 1: unattributed, discarded
      uint64_t rej_reset = 0;       // counter DECREASEs (backend restarts)
      uint64_t len_used[6] = {};    // fused lengths by bucket (<20|<64|<256|<1k|<4k|+;
                                    // bucket 0 exists because the gate is configurable)
      uint64_t len_rej[6] = {};     // gate-rejected lengths, same buckets
      // Innovation record (perf.md §3 fusion): ν = z − predicted mean, in ln
      // units, against predicted variance s2⁺+r. Well-calibrated beliefs make
      // mean(ν)≈0 and mean(ν²)≈mean(pred): the pair the snapshot reports.
      uint64_t cal_n = 0;
      double cal_nu = 0.0, cal_nu2 = 0.0, cal_pred = 0.0;
      // Transition mirrors for drain_tune_notes (edge-trigger storage).
      bool trust_shown = false;
      bool fit_shown = false;
      double fit_a1 = 0.0, fit_a2 = 0.0;
    } audit;
  };

  // #41 (decision #41, workplan §4.1): the two-parameter prefill estimator
  // for prompt_ms = intercept + slope·prompt_n (x = prompt_n, y = prompt_ms,
  // both fed ONLY from the ratio Ewma's own guard, measured tier only). The
  // exponentially-discounted sufficient-statistic set the normal equations
  // need — the same slow-half-life decay discipline Ewma::update runs, so
  // recency dominates without a history buffer (the module's pure-logic
  // contract) and the five doubles round-trip straight through the state
  // file. `last` timestamps the last feed (bookkeeping, not a statistic).
  struct PrefillFit {
    double n = 0.0;                    // discounted sample count
    double sx = 0.0, sy = 0.0;         // Σx, Σy
    double sxx = 0.0, sxy = 0.0;       // Σx², Σxy
    util::TimePoint last{};            // last feed (drives the decay dt)
  };

  struct State {
    BackendPerf bp;
    Measured md;
    PrefillFit pf;  // #41: written ONLY when Config::measured (the freeze)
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

  // #41 fit helpers (mtx_ held). Feed: decay ALL five sums by
  // 0.5^(dt/half_life_s) — dt from the fit's own `last`, same discipline as
  // the ratio Ewma (dt ≤ 0 ⇒ no decay, the sample still counts: idempotent
  // redelivery keeps n honest exactly like Ewma keeps samples honest) —
  // then add 1/x/y/x²/xy. A sample whose sums would land non-finite is
  // REJECTED without counting it (the Ewma::update boundary doctrine:
  // garbage may never make a fit trustworthy).
  void feed_fit_locked(PrefillFit& pf, double x, double y,
                       util::TimePoint now);
  // Derive at read (never mutates): den = n·sxx − sx²; zero variance hides
  // in the cancellation, so den must clear a RELATIVE epsilon of the n·sxx
  // scale. slope = (n·sxy − sx·sy)/den ms/token; intercept = (sy − slope·sx)/n
  // ms. True ONLY when n ≥ min_samples_prefill, den clears the epsilon,
  // slope > 0 and intercept ≥ 0 — a NEGATIVE floor would SUBSIDISE moving,
  // so it is denied, never clamped into a score. Degenerate (n < 2, den ≈ 0,
  // underflow, non-finite) ⇒ false with the outs untouched.
  bool derive_fit_locked(const PrefillFit& pf, double& slope_ms_per_tok,
                         double& intercept_ms) const;

  // Every states_ creator goes through HERE: tps_at indexes tps_by_k after
  // a cfg_.max_bins RANGE guard, not a size check — a State created without
  // its bins sized is a null-vector read on the FIRST scored request.
  // (The crash the measured-tier fleet's first request produced: startup
  // hints created bin-less States.)
  State& state_locked(const std::string& backend);  // mtx_ held
  static double ratio_at(const Curve& c, double k);  // continuous in k ≥ 1
  // One Kalman update (z = ln solo-rate observation, r = its variance):
  // random-walk prediction to `now`, lazy prior seeding, then fusion. The
  // innovation (z minus the prediction, against its predicted variance) is
  // recorded for the calibration ledger; `src` credits provenance
  // (1=client 2=probe 3=scoreboard, M7.1 decision #40).
  void fuse_locked(State& st, double z, double r, util::TimePoint now, int src);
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

  // ---- M7.1 fleet tuning ledger (decision #40; guarded by mtx_) --------------
  struct Tuning {
    uint64_t placements = 0, via_hot = 0, via_belief = 0, via_prior = 0;
    uint64_t migrations = 0;
    uint64_t div_hint = 0, div_rr = 0;  // stamped placements with a rival policy's
                                        // pick DIFFERENT (0-rival placements are
                                        // counted in neither: agreement by
                                        // emptiness would flatter the tuner)
    // Quote accumulators (decode-ms equivalents at the SAME tokens): the
    // fleet tok/s each policy WOULD have delivered, per request populations
    // that could price it — the hint quote covers only placements with a
    // priceable hint alternative, and the snapshot says so (quote_tokens vs
    // hint_tokens). Quotes, not bills.
    uint64_t tok_all = 0, tok_hint = 0, tok_rr = 0;
    double ms_all = 0.0, ms_hint = 0.0, ms_rr = 0.0;
  };
  Tuning tuning_;  // guarded by mtx_

  // Placement → completion matching for the quote: the price facts ride the
  // STASH (session-keyed), the tokens arrive with Done. Cap + FIFO: a quote
  // ledger losing its oldest unmatched entry costs one request's arithmetic,
  // never a wrong fleet number (the audit's own bound — decisions die at 512
  // in this repo; the bindings' cap is the precedent shape).
  struct QuoteE {
    std::string backend;
    double price = 0.0, alt_hint = 0.0, alt_rr = 0.0;
  };
  std::unordered_map<std::string, QuoteE> quotes_;
  std::deque<std::string> quote_order_;  // FIFO eviction order
  static constexpr size_t kQuoteCap = 512;
};

}  // namespace llmp::perf

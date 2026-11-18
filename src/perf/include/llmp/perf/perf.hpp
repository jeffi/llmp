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
  struct State { BackendPerf bp; };

  Config cfg_;
  mutable std::mutex mtx_;
  std::unordered_map<std::string, State> states_;  // guarded by mtx_
  // Deployment-wide average generated length (M6d tokens_est input). GLOBAL
  // on purpose: a per-backend mean would skew same-request comparisons.
  Ewma gen_tokens_;  // guarded by mtx_
};

}  // namespace llmp::perf

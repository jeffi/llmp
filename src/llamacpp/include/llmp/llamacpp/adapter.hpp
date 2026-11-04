#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <llmp/core/backend.hpp>
#include <llmp/core/router.hpp>
#include <llmp/http/client.hpp>
#include <llmp/json/json.hpp>
#include <llmp/status/events.hpp>
#include <llmp/util/log.hpp>
#include <llmp/util/options.hpp>
#include <llmp/util/time.hpp>

namespace llmp::llamacpp {

using core::BackendId;  // spec writes BackendId unqualified (llmp-spec §5)

// NOTE(m0): forward-declared for HealthPoller's ctor (spec lists it after).
class ModelRegistry;

struct SlotInfo { int64_t id; std::string state;
                  int64_t n_ctx=0, n_prompt=0, n_cache=0, n_predict=0;
                  bool cache_prompt=false; std::string prompt_id; };

class Adapter {                    // per-backend
 public:
  Adapter(BackendId, http::Client&, status::StatusSink* = nullptr,
          util::LogLevel = util::LogLevel::Info);
  // health + models (called by the health-poller thread): ALL control-plane
  // calls in this module go through http::Client::probe / probe_post — a
  // DEDICATED (non-pooled) connection bounded end-to-end by Config::probe_timeout
  // (← --probe-timeout, default 5 s). They NEVER ride the keep-alive pool nor
  // inherit the 600 s non-stream REQUEST read timeout (§8).
  bool probe_health(util::TimePoint now, std::string& err);   // GET /health
  std::optional<std::vector<std::string>> refresh_models(std::string& err);
  // slots (observability + optional cleanup):
  std::optional<std::vector<SlotInfo>> get_slots(std::string& err);   // 501 → nullopt, not an error state
  // optional eviction cleanup (--erase-on-evict, default OFF): erases IDLE
  // slots showing cached content (n_cache > 0 || n_prompt > 0; both absent →
  // erase every idle slot). NEVER processing/paused. Failures reported via
  // EvAlert{erase_failed}, never propagated to routing state.
  int erase_idle_slots(std::string& err, util::TimePoint now);
  // gauges (pulled by StatusModel, llmp-spec §5.5 C18):
  uint64_t erase_count() const;    // successful erase actions
  util::TimePoint last_erase() const;

 private:
  // NOTE(M4): PUBLIC surface byte-identical to the frozen stub; everything
  // below is private state + helpers (house style: router.hpp NOTE(M3)).
  // HealthPoller reads sink_ to emit EvAlert{probe_iteration_overrun}: the
  // frozen HealthPoller ctor takes no StatusSink (llamacpp.md §2), so the
  // per-adapter sink is the only wired path to the console — the poller uses
  // the first non-null one. Resolved ambiguity, reported.
  friend class HealthPoller;

  // Shared body of get_slots()/erase_idle_slots(); *http_status receives the
  // status line when a response arrived (0 on transport failure) so the erase
  // path can distinguish 501 (feature unavailable) from plain failures.
  enum class SlotsRead { Ok, Unsupported, Failed };
  SlotsRead read_slots(std::vector<SlotInfo>* out, int* http_status,
                       std::string& err) const;

  BackendId id_;
  http::Client& client_;
  status::StatusSink* sink_;
  util::LogLevel level_;
  uint32_t consecutive_fails_ = 0;   // §3: "3 consecutive" in probe err text
  uint64_t erase_count_ = 0;
  util::TimePoint last_erase_{};
  util::TimePoint last_erase_attempt_{};
  bool has_erase_attempt_ = false;   // attempt-time valid (t0 is a legal now)
  bool slots_unsupported_ = false;   // 501 seen: warn-once, stop attempting (§3)
  // NOTE(M4): debounce window = 1 s = the util::Options::tick_interval DEFAULT;
  // the frozen ctor injects no Options, and the app's maintenance ticker calls
  // erase_idle_slots at that cadence anyway (app-integration §1.3). "At most
  // once per tick_interval" (§3) is therefore enforced with the pinned default.
  static constexpr util::Duration kEraseDebounce{1000};
};

class HealthPoller {               // drives probes for all backends on a ticker
 public:
  HealthPoller(std::vector<Adapter*>&, core::Router&, ModelRegistry&,
               const util::Options&);
  void tick(util::TimePoint now);  // called by the maintenance ticker thread;
                                   // own class holds no thread (testability)
                                   // — feeds Router::on_health (C14) and
                                   // ModelRegistry::update (C15)
  // Dual cadence (llmp-spec §7.4): Healthy probed every --health-interval,
  // Unhealthy every --offline-probe-interval; all probed once at startup;
  // --health-interval 0 disables probing (backends start Healthy). Probes run
  // SERIALLY, each fully bounded by --probe-timeout; an iteration overrunning
  // --health-interval emits EvAlert{probe_iteration_overrun} once per
  // down→overrun transition.

 private:
  // NOTE(M4): PRIVATE state/helpers only — frozen public surface unchanged.
  // NOTE(M4): adapters_[i] ↔ BackendId i+1 ↔ opts_.backends[i]: BackendRegistry
  // assigns ids 1-based in Options order (backend.hpp NOTE(M3)) and the app
  // builds one Adapter per backend in that same order (app-integration §1.2).
  // The frozen ctor carries no id list, so positional identity is the contract.
  struct PerBackend {
    bool probed_once = false;
    util::TimePoint probe_at{};          // last probe (slow-cadence anchor)
    util::TimePoint next_due{};          // health probe schedule (dual cadence)
    bool models_done = false;
    util::TimePoint next_models_due{};   // every health_interval * 4 (§3)
  };
  void emit_alert(const char* code, const std::string& detail);
  status::StatusSink* alert_sink() const;  // first adapter carrying a sink

  std::vector<Adapter*>& adapters_;
  core::Router& router_;
  ModelRegistry& models_;
  const util::Options& opts_;
  std::vector<PerBackend> state_;
  bool trust_applied_ = false;           // --health-interval 0: Healthy once
  bool overrun_latched_ = false;         // one alert per down→overrun cycle
};

// Model registry for /v1/models aggregation (union of backends' model ids with
// their aliases; first-seen backend wins for duplicate ids):
class ModelRegistry {
 public:
  void update(BackendId, std::vector<std::string> model_ids);
  json::Value oai_models_document() const;

 private:
  // NOTE(M4): PRIVATE state only — frozen public surface unchanged. Union of
  // every backend's ids, deduplicated, in FIRST-SEEN order (§2 comment);
  // owners_ tracks which backend reported each id so an id survives until its
  // last reporter drops it (a refresh failure never calls update → stale
  // document kept, llamacpp §3).
  // NOTE(M4): created = "llmp start epoch" (§3): the frozen class exposes no
  // ctor, so the epoch is captured lazily on the first update() — the app's
  // startup probe calls update within the first poller tick, which is the
  // startup moment for every practical purpose.
  std::vector<std::string> order_;   // first-seen order of ids (dedup'd)
  std::map<std::string, std::set<BackendId>> owners_;
  int64_t start_epoch_ = 0;
};

}  // namespace llmp::llamacpp

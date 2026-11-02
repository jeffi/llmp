#pragma once
#include <cstdint>
#include <optional>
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
  // NOTE(m0): per-backend state (id/client/sink/level + erase counters) lands
  // with the real impl; M0 ctor ignores its args (inert stub fields would trip
  // -Wunused-private-field).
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
};

// Model registry for /v1/models aggregation (union of backends' model ids with
// their aliases; first-seen backend wins for duplicate ids):
class ModelRegistry {
 public:
  void update(BackendId, std::vector<std::string> model_ids);
  json::Value oai_models_document() const;
};

}  // namespace llmp::llamacpp

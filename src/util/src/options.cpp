#include <llmp/util/options.hpp>

#include <cmath>
#include <string>
#include <unordered_set>

#include <llmp/util/time.hpp>

namespace llmp::util {
namespace {

// Durations must be non-negative; the -1ms INDEFINITE sentinel is legal
// (00-infra §4). Negative anything else is a programming/config error.
bool duration_ok(Duration d) { return is_indefinite(d) || d.count() >= 0; }

std::string backend_error(const BackendOpt& b) {
  if (b.name.empty()) return "backend with empty name (NAME=URL)";
  if (b.port == 0)
    return "backend '" + b.name + "': port 0 is not a valid backend port";
  if (b.slots < 1)
    return "backend '" + b.name + "': slots must be >= 1 (got " + std::to_string(b.slots) + ")";
  if (!std::isfinite(b.speed) || b.speed <= 0.0)
    return "backend '" + b.name + "': speed must be > 0 (got " + std::to_string(b.speed) + ")";
  if (b.pool_class.size() > 64)
    return "backend '" + b.name + "': class must be at most 64 chars";
  return "";
}

}  // namespace

const char* to_string(TuneLevel t) {
  switch (t) {
    case TuneLevel::Off: return "off";
    case TuneLevel::Observe: return "observe";
    case TuneLevel::Speed: return "speed";
    case TuneLevel::Load: return "load";
    case TuneLevel::Cache: return "cache";
    case TuneLevel::Measured: return "measured";
  }
  return "off";  // unreachable: the switch covers every enumerator
}

std::string validate(const Options& o) {
  // Constraints per llmp-spec §5.1 (+ §7.3 retries rule). "" = OK; the
  // message must name the offending item (§2 behavior notes: actionable).
  if (o.backends.empty())
    return "no backends configured: pass at least one --backend NAME=URL (see --help)";
  std::unordered_set<std::string> names;
  for (const auto& b : o.backends) {
    const std::string err = backend_error(b);
    if (!err.empty()) return err;
    if (!names.insert(b.name).second)
      return "duplicate backend name '" + b.name + "'";
  }
  if (o.retries < 1)
    return "--retries must be >= 1 (got " + std::to_string(o.retries) + ")";  // §7.3
  if (o.max_clients < 1)
    return "--max-clients must be >= 1 (got " + std::to_string(o.max_clients) + ")";
  if (o.max_bindings < 1) return "--max-bindings must be >= 1";
  if (o.prefix_block < 1) return "--prefix-block must be >= 1 byte";
  if (!std::isfinite(o.warm_penalty) || o.warm_penalty < 0.0)
    return "--warm-penalty must be a finite multiplier >= 0";

  struct { const char* flag; Duration d; } durations[] = {
      {"--queue-timeout", o.queue_timeout},
      {"--cache-reserve", o.cache_reserve},
      {"--session-ttl", o.session_ttl},
      {"--health-interval", o.health_interval},
      {"--offline-probe-interval", o.offline_probe_interval},
      {"--probe-timeout", o.probe_timeout},
      {"--idle-conn-reap", o.idle_conn_reap},
      {"--tick-interval", o.tick_interval},
      {"--status-interval", o.status_interval},
      {"--client-idle-timeout", o.client_idle_timeout},
      {"--connect-timeout", o.connect_timeout},
      {"--state-save-interval", o.state_save_interval},
      {"--stat-ttl", o.stat_ttl},
      {"--tune-half-life", o.tune_half_life},
      {"--migrate-dwell", o.migrate_dwell},
      {"--migrate-cooldown", o.migrate_cooldown},
  };
  for (const auto& e : durations)
    if (!duration_ok(e.d))
      return std::string(e.flag) + " must be >= 0 or 'inf' (got " +
             std::to_string(e.d.count()) + " ms)";
  // M6c/decision #35: at --tune=off the perf pipeline is entirely unwired,
  // so a state file would be a silently dead flag — fail fast instead.
  if (o.tune == TuneLevel::Off && !o.state_file.empty())
    return "--state-file requires --tune=observe or higher (at --tune=off "
           "nothing is collected, so nothing would be persisted)";
  // Measured tier (decision #39). A probe is a REAL decode on a REAL box —
  // the floor is against hammering (same doctrine as the /metrics 5 s
  // floor); 'inf' is the documented disable. The margin needs no bound:
  // <= 1.0 is the documented off switch, negative/inf values simply never
  // pass a ratio test, and MeasuredPolicy treats them as disabled.
  if (!is_indefinite(o.probe_interval) && o.probe_interval.count() < 5000)
    return "--probe-interval must be >= 5 or 'inf' (a probe is a real decode "
           "on a real box)";
  if (o.probe_tokens < 1 || o.probe_tokens > 4096)
    return "--probe-tokens must be 1-4096 (got " + std::to_string(o.probe_tokens) + ")";
  if (!std::isfinite(o.migrate_margin) || o.migrate_margin < 0.0)
    return "--migrate-margin must be a finite number >= 0 (0 disables the veto)";
  // M6f/decision #38: bindings ride the SAME doc as perf state — no second
  // file, and the atomic-write discipline is already proven there. Fail fast
  // on a dead flag, same doctrine as #35 above.
  if (o.persist_bindings && o.state_file.empty())
    return "--persist-bindings requires --state-file (bindings have no file "
           "to live in without one)";
  if (o.tune_min_samples < 1)
    return "--tune-min-samples must be >= 1";

  // Dashboard (v0.3). The token is compared with constant_time_equal and
  // injected into the page, so it is bounded here (its lexical form is checked
  // where it is parsed); empty = the app mints one at startup.
  if (o.ui_token.size() > 128)
    return "--ui-token must be 1-128 chars of [A-Za-z0-9_-]";
  if (o.ui_max_streams < 1)
    return "--ui-max-streams must be >= 1 (got " + std::to_string(o.ui_max_streams) + ")";
  // Each stream is a held worker thread (§4.4 T2): a dashboard must never be
  // able to eat the whole connection budget the proxy exists to serve.
  if (o.ui && o.ui_max_streams > o.max_clients)
    return "--ui-max-streams (" + std::to_string(o.ui_max_streams) +
           ") exceeds --max-clients (" + std::to_string(o.max_clients) +
           "); every stream holds one of those worker threads";
  if (o.ui_interval.count() < 1 || is_indefinite(o.ui_interval))
    return "--ui-interval must be > 0 (got " + std::to_string(o.ui_interval.count()) +
           " ms; 'inf' would leave the stream with no tick)";
  if (o.ui_slots_interval.count() < 1 || is_indefinite(o.ui_slots_interval))
    return "--ui-slots-interval must be > 0";
  // The findings that priced this poll (478 MB/day of loopback bytes and
  // ~8 640 stdlib connections/day on a 4-backend fleet at 10 s) are also the
  // reason a fast tier is refused rather than warned about: "never at the
  // 1-2 s tier" is a decision, and validate() is where decisions bind.
  if (o.ui_backend_metrics_interval.count() < 5000 ||
      is_indefinite(o.ui_backend_metrics_interval))
    return "--ui-backend-metrics-interval must be >= 5 (the /metrics poll is a slow tier by design)";
  // 'inf' is meaningful here: never age a stream out (the browser keeps its
  // connection until it closes).
  if (!is_indefinite(o.ui_stream_max_age) && o.ui_stream_max_age.count() < 1)
    return "--ui-stream-max-age must be > 0 or 'inf'";
  return "";
}

}  // namespace llmp::util

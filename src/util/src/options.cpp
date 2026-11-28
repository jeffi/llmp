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
  return "";
}

}  // namespace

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
  // M6f/decision #38: bindings ride the SAME doc as perf state — no second
  // file, and the atomic-write discipline is already proven there. Fail fast
  // on a dead flag, same doctrine as #35 above.
  if (o.persist_bindings && o.state_file.empty())
    return "--persist-bindings requires --state-file (bindings have no file "
           "to live in without one)";
  if (o.tune_min_samples < 1)
    return "--tune-min-samples must be >= 1";
  return "";
}

}  // namespace llmp::util

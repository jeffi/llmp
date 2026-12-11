#pragma once
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <llmp/util/log.hpp>
#include <llmp/util/time.hpp>

namespace llmp::util {

// llmp-spec §5.1 — the ONLY configuration representation in the system.
// Values here are the pinned defaults (llmp-spec §9); spec prose spells them
// as chrono literals — spelled out here to keep headers using-free.
enum class BoundFullPolicy { Wait, Spill, Reject };

// Self-tuning tiers (self-tuning.md §5, decisions #35/#36/#37, #39). Off = perf
// completely unwired (byte-identical v0.1.1). Observe = collect + expose,
// route as off. Speed = placement uses measured tps@1 where hot
// (core::TunedPolicy). Load = predicted-throughput scoring (core::
// LoadPolicy, §7.1 load tier). Cache = load + arithmetic replaces the
// binary warm penalty where it can price the trade (core::CachePolicy).
// Measured = cache + the Kalman posterior over solo rate fills cold bins,
// idle-time probing keeps it fresh, and a sustained margin can move a bound
// session (core::MeasuredPolicy, §7.1 measured tier, decision #39).
enum class TuneLevel { Off, Observe, Speed, Load, Cache, Measured };

// The CLI spelling of a tier (argparse accepts it, the banner and /stats print
// it) — one place so a printed tier is always re-enterable on the command line.
const char* to_string(TuneLevel);

struct BackendOpt {
  std::string name;              // "jaguar"
  std::string host;              // parsed from URL (v1: http only)
  uint16_t    port;
  int         slots = 1;         // mirrors llama-server -np
  double      speed = 1.0;       // relative tok/s weight
  std::string model;             // optional; informational in v1
  std::string pool_class;        // optional class= tag (M7, decision #39):
                                 // measured-tier pooling of the fitted
                                 // concurrency curve + level prior;
                                 // informational at every lower tier
};

struct Options {                 // default-constructible; every field defaulted
  std::string listen_host = "127.0.0.1";
  uint16_t    listen_port = 8108;
  std::vector<BackendOpt> backends;
  Duration queue_timeout   = std::chrono::seconds(120);      // Duration supports INDEFINITE sentinel
  BoundFullPolicy bound_full_policy = BoundFullPolicy::Wait;  // Wait|Spill|Reject
  Duration cache_reserve   = std::chrono::seconds(600);      // keep freed backend reserved for last session
  Duration session_ttl     = std::chrono::seconds(1800);     // binding lifetime without a hit
  size_t   max_bindings    = 1024;      // LRU cap on affinity bindings
  size_t   prefix_block    = 1024;      // bytes per affinity checkpoint block
  double   warm_penalty    = 0.25;      // multiplier for warm-for-other-session backend
  bool     warm_penalty_enabled = true;
  int      retries         = 2;         // attempts total on connect-failure-before-head
  Duration health_interval = std::chrono::seconds(15);       // healthy-backends probe; 0 disables all
  Duration offline_probe_interval = std::chrono::seconds(60); // unhealthy-backends re-probe cadence
  Duration probe_timeout = std::chrono::seconds(5);          // bounds the ENTIRE probe transaction
                                        // (connect + head + body) per probe per
                                        // backend, on a dedicated non-pooled
                                        // connection (llamacpp §2, §8)
  Duration idle_conn_reap  = std::chrono::seconds(120);
  Duration tick_interval   = std::chrono::seconds(1);
  bool     erase_on_evict  = false;
  size_t   max_body_bytes  = 64ull << 20;
  int      max_clients     = 128;
  std::vector<std::string> api_keys;    // empty = no auth; from $LLMP_API_KEY and/or --api-key (deprecated)
  LogLevel log_level = LogLevel::Info;
  std::string log_file;                 // empty = stderr
  bool     log_json = false;
  Duration status_interval = std::chrono::seconds(10);       // console status line; 0 disables
  bool     request_log = true;          // --no-request-log suppresses done lines
  bool     send_backend_header = true;  // --no-backend-header opt-out (§8)
  Duration client_idle_timeout = std::chrono::seconds(3600); // server-side keep-alive idle (§8)
  Duration connect_timeout     = std::chrono::seconds(5);    // client-side (§8)

  // Self-tuning persistence (M6b, self-tuning.md §6, llmp-spec §5.6):
  // state_file EMPTY (default) disables load AND save entirely — behavior
  // byte-identical to v0.1.1. Save cadence additionally always includes the
  // final write during the §9 shutdown drain. stat_ttl bounds load-time age.
  std::string state_file;
  Duration state_save_interval = std::chrono::seconds(60);   // 0 = shutdown-only
  Duration stat_ttl = std::chrono::seconds(604800);          // 7 d
  // M6f (self-tuning.md §7, decision #38): additionally persist the affinity
  // binding table inside the same state doc (root-level additive `bindings`
  // array). Requires state_file (validate); reload is best-effort — stale KV
  // after a llama restart only mis-routes ONE request, which re-binds.
  bool persist_bindings = false;

  // Self-tuning tiers (M6c, self-tuning.md §5, decision #35). tune=Off (the
  // default) unwires the perf pipeline entirely; the two PerfModel knobs are
  // only consulted when a tier is active.
  TuneLevel tune = TuneLevel::Off;
  uint64_t  tune_min_samples = 20;                           // hot gate
  Duration  tune_half_life   = std::chrono::seconds(600);    // slow EWMA

  // Measured tier (M7, llmp-spec §7.1/§9, decision #39) — consulted ONLY at
  // --tune=measured (validate() cannot see "was set", same doctrine as
  // --tune-half-life: parseable anywhere, dead weight below the tier).
  // probe_interval INDEFINITE disables probing; the floor is a floor against
  // hammering (a probe is a real decode on a real box, §5.3 probing ledger).
  Duration probe_interval    = std::chrono::seconds(300);
  int      probe_tokens      = 32;    // decode length of one synthetic probe
  // Migration veto (Router bound branch, §7.1): margin <= 1.0 disables it.
  double   migrate_margin    = 1.25;
  Duration migrate_dwell     = std::chrono::seconds(45);
  Duration migrate_cooldown  = std::chrono::seconds(600);

  // Dashboard (v0.3, dashboard.md). The /stats JSON contract exists
  // unconditionally (llmp-spec §5.3); these gate the browser-facing surface —
  // the page document, the SSE stream, and the llama-server /slots poll.
  bool     ui = true;                  // --no-ui ⇒ /ui and /stats/stream 404
  std::string ui_token;                // "" = mint one at startup (app logs it)
  Duration   ui_interval = std::chrono::seconds(1);          // stream tick cadence
  int        ui_max_streams = 4;       // concurrent SSE workers held (they are
                                       // threads: §1 "not built for 1000s")
  Duration   ui_stream_max_age = std::chrono::seconds(3600); // client reconnects;
                                       // 'inf' = never close on age
  bool     ui_slots = true;            // poll llama-server /slots for the KV panel
  Duration ui_slots_interval = std::chrono::seconds(2);
  // Backend scoreboard (v0.4): poll the vendor /metrics (a NON-llama.cpp JSON
  // document; stock builds 404 or answer Prometheus text — both latch off).
  // Default OFF because the bill is not free: the fleet's stdlib server costs
  // one fresh connection and ~15 ungzipped KB per backend per poll. The
  // answer — backend-granularity liveness ("generating" while every /slots
  // word says idle), the backend's own queue depth, and its KV-reuse ratio —
  // is what no other endpoint can say.
  bool     ui_backend_metrics = false;
  Duration ui_backend_metrics_interval = std::chrono::seconds(10);
};

// Returns "" if OK: e.g. backends non-empty, unique names, ports in range,
// speed > 0, slots ≥ 1 (util.md §1).
std::string validate(const Options&);

}  // namespace llmp::util

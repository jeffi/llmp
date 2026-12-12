// Hand-written CLI parser for the full llmp v1 surface (llmp-spec §9).
// Error style: in-band — one-line actionable messages naming the offending
// token; the app prints them and exits 2 (usage/config errors, §9).
#include <llmp/util/argparse.hpp>

#include <llmp/version.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include <llmp/util/str.hpp>

namespace llmp::util {
namespace {

std::string quoted(std::string_view s) { return "'" + std::string(s) + "'"; }

std::string help_text(std::string_view prog) {
  std::string h;
  h += "usage: ";
  h += prog;
  h += R"( [options]

All SEC arguments accept fractional seconds: "120", "0.2", "1.5s", "5m", "inf".

Secrets / environment: the API key can come from $LLMP_API_KEY instead of the
command line — a key passed as a flag is visible to any local user via `ps`.
Precedence: defaults < environment < flags (both $LLMP_API_KEY and --api-key
add to the accepted-key set; neither set = open proxy). More options may adopt
the LLMP_<FLAG> environment form later.

Backends (at least one required):
  --backend NAME=URL[,slots=N][,speed=F][,model=M][,class=S]   repeatable
      URL: http://host[:port][/prefix]  (omitted port -> 80; commas inside URLs
      must be %-encoded)
      class=S: measured-tier pooling tag (§7.1) — backends with the same class
      share the fitted concurrency curve, and a class sibling's trusted level
      centers a newcomer's prior; informational at every lower tier
      example: --backend jaguar=http://127.0.0.1:18001,slots=2,speed=2.0

Server:
  --host HOST                     default 127.0.0.1 (IPv6 literal / :: ok)
  --port N                        default 8108
  --max-clients N                 default 128
  --api-key KEY                   DEPRECATED (visible in `ps`); repeatable.
                                  Prefer $LLMP_API_KEY. Neither = open proxy
  --client-idle-timeout SEC       default 3600

Routing / affinity:
  --queue-timeout SEC|inf         default 120
  --bound-full-policy wait|spill|reject     default wait
  --cache-reserve SEC             default 600   (0 disables reservation)
  --session-ttl SEC               default 1800
  --max-bindings N                default 1024
  --prefix-block N                default 1024 bytes
  --warm-penalty F                default 0.25
  --no-warm-penalty
  --retries N                     default 2 total attempts (>= 1)

llama.cpp integration:
  --health-interval SEC           default 15 (poll Healthy backends); 0 disables
  --offline-probe-interval SEC    default 60 (re-probe Unhealthy backends)
  --probe-timeout SEC             default 5 (entire probe transaction)
  --idle-conn-reap SEC            default 120
  --connect-timeout SEC           default 5 (DNS included)
  --erase-on-evict                default off
  --tick-interval SEC             default 1

Limits / logging / status:
  --max-body-bytes N              default 64MiB
  --log-level error|warn|info|debug|trace     default info
  --log-file PATH                 default stderr; append mode; NO rotation
  --log-json                      stderr becomes the JSONL event stream
  --status-interval SEC           default 10; 0 disables
  --no-request-log                suppress per-request "done" console lines
  --no-backend-header             omit X-LLMP-Backend response header

Self-tuning (M6):
  --tune off|observe|speed|load|cache|measured
                                  default off = perf pipeline fully unwired
                                  (routing and /stats identical to v0.1.1);
                                  observe = collect stats, route unchanged;
                                  speed = placement uses measured tps@1 where
                                  hot (falls back to the speed= hint cold);
                                  load = placement predicts completion time
                                  (tps@k_after, prefill of uncached bytes,
                                  queue wait) and scores throughput (§7.1);
                                  cache = load + measured arithmetic replaces
                                  the binary warm penalty where it can price
                                  the stay-warm vs move trade (§7.1);
                                  measured = cache + a Kalman posterior over
                                  each backend's solo rate fills cold bins,
                                  idle-time probing keeps it fresh, and a
                                  sustained margin can move a bound session
                                  (§7.1 measured tier, decision #39)
  --tune-min-samples N            default 20; hot gate: samples in a stat bin
                                  before a measurement outranks its hint
  --tune-half-life SEC            default 600; EWMA half-life of the estimates
  --state-file PATH               persist perf stats across restarts (requires
                                  --tune=observe+); unset = OFF (no file I/O)
  --persist-bindings              also persist affinity bindings in the state
                                  file (requires --state-file); reload is
                                  best-effort — a llama restart voids KV, and
                                  one stale binding only mis-routes one request
  --state-save-interval SEC       default 60 (final write always happens
                                  during shutdown drain); 0 = shutdown only
  --stat-ttl SEC                  default 604800 (7 d); loaded samples older
                                  than this are ignored

Measured tier (M7 — only consulted at --tune=measured):
  --probe-interval SEC            default 300; cadence of the idle-time decode
                                  probes that keep the posterior fresh (§7.1);
                                  inf disables probing entirely (floor 5 — a
                                  probe is a real decode on a real box)
  --probe-tokens N                default 32; decode length of one synthetic
                                  probe (prices the decode phase, stays short —
                                  the probe connection's cap is --probe-timeout)
  --migrate-margin F              default 1.25; sustained score factor an
                                  alternative must show before a BOUND session
                                  is moved off its backend; 0 or <= 1 disables
                                  the migration veto (§7.1 migration note)
  --migrate-dwell SEC             default 45; how long the margin must persist
                                  (per session witness) before the veto fires
  --migrate-cooldown SEC          default 600; minimum gap between two
                                  migrations of the same session

Dashboard (browser status page + JSON/SSE stats):
  --no-ui                         serve no dashboard: /ui and /stats/stream
                                  answer 404. GET /stats exists either way, and
                                  so does --ui-slots polling: it feeds that
                                  document, not just the page
  --ui-token TOKEN                credential for /stats and /stats/stream (a
                                  separate, read-only credential: the API key is
                                  NEVER sent to a browser, and the page cannot
                                  perform any mutation). $LLMP_UI_TOKEN is the
                                  `ps`-invisible form; unset = a random token is
                                  minted at startup and logged once. The page is
                                  handed it automatically, which means anyone who
                                  can reach the listen port can READ stats
                                  (default bind 127.0.0.1; remote use is
                                  ssh-tunnel-only, §2)
  --ui-interval SEC               default 1; stream tick cadence
  --ui-max-streams N              default 4 concurrent streams; each holds one
                                  worker thread (counts against --max-clients)
  --ui-stream-max-age SEC         default 3600; the page reconnects on close, so
                                  a half-open tab cannot hold a thread forever;
                                  inf = never close on age
  --ui-slots                      poll llama-server /slots for the per-slot KV
                                  panel (on by default; needs llama-server run
                                  with slot reporting — one that answers 501 is
                                  asked once, ever, and reported "unsupported")
  --no-ui-slots                   do not poll /slots at all — this, not --no-ui,
                                  is the flag that stops that backend traffic
  --ui-slots-interval SEC         default 2 (own cadence on the health-poller
                                  thread, healthy backends only, each read
                                  bounded by --probe-timeout)
  --ui-backend-metrics            poll the backend's vendor /metrics for the
                                  scoreboard line (OFF by default): the
                                  document is NOT llama.cpp-standard (stock
                                  builds 404 or answer Prometheus text — both
                                  are noted once, ever), and each poll costs
                                  one fresh connection and ~15 KB to the
                                  backend. What it buys is what no llama.cpp
                                  endpoint says: liveness at backend
                                  granularity, the backend's own queue depth,
                                  and its KV-reuse ratio
  --no-ui-backend-metrics         the default, stated explicitly
  --ui-backend-metrics-interval S default 10 (same poller thread and rules as
                                  --ui-slots; a slower cadence is the point)
  -h, --help                      show this help
  -V, --version                   show version
)";
  return h;
}

std::string version_line() {
  // llmp-spec §9: "llmp <version> (<build type>, <compiler>)"
  return std::string("llmp ") + llmp::version() + " (" + llmp::build_type() + ", " +
         llmp::compiler() + ")\n";
}

bool parse_u64(std::string_view sv, uint64_t& out) {
  if (sv.empty()) return false;
  uint64_t v = 0;
  for (const char c : sv) {
    if (c < '0' || c > '9') return false;
    if (v > (0xFFFFFFFFFFFFFFFFull - 9) / 10) return false;
    v = v * 10 + static_cast<uint64_t>(c - '0');
  }
  out = v;
  return true;
}

// ---------------- backend spec ----------------
// NAME=URL[,slots=N][,speed=F][,model=M][,class=S]. Strict: every failure
// names what was wrong inside the offending spec. Returns the error text
// ("" = OK).
std::string parse_backend_into(std::string_view spec, Options& opts) {
  const std::vector<std::string_view> fields = split(spec, ',');
  if (fields.empty()) return "empty --backend spec";  // split never returns empty, belt & braces

  // First field: NAME=URL
  const std::string_view first = fields[0];
  const size_t eq = first.find('=');
  if (eq == std::string_view::npos)
    return "expected NAME=URL, got " + quoted(spec);
  BackendOpt b;
  b.name = std::string(trim(first.substr(0, eq)));
  const std::string_view url = trim(first.substr(eq + 1));
  if (b.name.empty()) return "empty backend NAME in " + quoted(spec);
  if (url.empty()) return "empty backend URL in " + quoted(spec);

  // URL: http://host[:port][/prefix] (llmp-spec §8 grammar).
  if (starts_with_ic(url, "https://"))
    return quoted(spec) + ": TLS not supported; use an ssh tunnel";
  if (!starts_with_ic(url, "http://"))
    return quoted(spec) + ": unsupported URL scheme (expected http://host[:port][/prefix])";
  std::string_view rest = url.substr(7);  // past "http://" (scheme already matched ic)

  std::string host;
  std::string_view port_str;
  bool has_colon = false;
  if (!rest.empty() && rest[0] == '[') {  // IPv6 literal: [::1]:8080
    const size_t close = rest.find(']');
    if (close == std::string_view::npos)
      return quoted(spec) + ": unterminated IPv6 host literal in URL";
    host = std::string(rest.substr(1, close - 1));
    rest = rest.substr(close + 1);
    if (!rest.empty() && rest[0] == ':') {
      has_colon = true;
      const size_t slash = rest.find('/');
      port_str = rest.substr(1, slash == std::string_view::npos ? std::string_view::npos
                                                                : slash - 1);
    }
  } else {
    const size_t colon = rest.find(':');
    const size_t slash = rest.find('/');
    const size_t host_end = std::min(colon, slash);
    host = std::string(rest.substr(0, host_end));
    if (colon != std::string_view::npos && (slash == std::string_view::npos || colon < slash)) {
      has_colon = true;
      const size_t port_end = slash == std::string_view::npos ? rest.size() : slash;
      port_str = rest.substr(colon + 1, port_end - colon - 1);
    }
  }
  if (host.empty()) return quoted(spec) + ": empty host in URL";
  if (host.find_first_of(" \t") != std::string::npos)
    return quoted(spec) + ": host must be %-encoded where needed";
  // Commas (and any other reserved bytes) inside the URL arrive %-encoded.
  b.host = percent_decode(host);

  if (!has_colon) {
    b.port = 80;  // §8: omitted port -> 80
  } else {
    uint64_t p = 0;
    if (!parse_u64(port_str, p) || p < 1 || p > 65535)
      return quoted(spec) + ": invalid port '" + std::string(port_str) +
             "' in URL (must be 1-65535)";
    b.port = static_cast<uint16_t>(p);
  }
  // NOTE: the optional path prefix is accepted and ignored in v1 — BackendOpt
  // (frozen, llmp-spec §5.1) carries host+port only.

  // Optional fields: slots=N, speed=F, model=M, class=S (each at most once).
  bool have_slots = false, have_speed = false, have_model = false,
       have_class = false;
  for (size_t i = 1; i < fields.size(); ++i) {
    const std::string_view f = fields[i];
    const size_t feq = f.find('=');
    if (feq == std::string_view::npos)
      return "unknown --backend field " + quoted(f) + " in " + quoted(spec) +
             " (expected slots=, speed=, model=, or class=)";
    const std::string_view key = f.substr(0, feq);
    const std::string_view val = f.substr(feq + 1);
    if (key == "slots") {
      if (have_slots) return "duplicate 'slots=' in " + quoted(spec);
      uint64_t n = 0;
      if (!parse_u64(val, n) || n > 0x7FFFFFFFull)
        return "invalid slots='" + std::string(val) + "' in " + quoted(spec);
      b.slots = static_cast<int>(n);  // >= 1 enforced by validate()
      have_slots = true;
    } else if (key == "speed") {
      if (have_speed) return "duplicate 'speed=' in " + quoted(spec);
      if (val.empty() || val.size() > 64)
        return "invalid speed='" + std::string(val) + "' in " + quoted(spec);
      const std::string vs(val);
      char* end = nullptr;
      const double d = std::strtod(vs.c_str(), &end);
      if (end != vs.c_str() + vs.size() || !std::isfinite(d))
        return "invalid speed='" + std::string(val) + "' in " + quoted(spec);
      b.speed = d;  // > 0 enforced by validate()
      have_speed = true;
    } else if (key == "model") {
      if (have_model) return "duplicate 'model=' in " + quoted(spec);
      b.model = std::string(val);
      have_model = true;
    } else if (key == "class") {
      if (have_class) return "duplicate 'class=' in " + quoted(spec);
      if (val.empty()) return "empty class= in " + quoted(spec);
      b.pool_class = std::string(val);  // <= 64 chars enforced by validate()
      have_class = true;
    } else {
      return "unknown --backend option '" + std::string(key) + "' in " + quoted(spec) +
             " (expected slots=, speed=, model=, or class=)";
    }
  }
  opts.backends.push_back(std::move(b));
  return "";
}

}  // namespace

std::optional<BackendOpt> parse_backend_spec(std::string_view spec) {
  Options scratch;
  if (!parse_backend_into(spec, scratch).empty()) return std::nullopt;
  return scratch.backends.front();
}

ParseResult parse_args(int argc, char** argv, const Options& base) {
  Options o = base;  // phase 1: defaults (future: --config file); phase 2: flags
  const std::string_view prog = (argc > 0 && argv[0] != nullptr)
                                    ? std::string_view(argv[0])
                                    : std::string_view("llmp");

  // One-time deprecation notice for --api-key (fires on first use this run).
  bool warned_api_key_deprecation = false;
  // An explicit --ui-token (even --ui-token=) outranks $LLMP_UI_TOKEN: the
  // minted-at-startup choice must be expressible while a token is in the env.
  bool saw_ui_token = false;

  for (int i = 1; i < argc; ++i) {
    if (argv[i] == nullptr) continue;
    const std::string_view a = argv[i];

    if (a == "-h" || a == "--help") {
      std::fputs(help_text(prog).c_str(), stdout);
      return ParseResult{0};
    }
    if (a == "-V" || a == "--version") {
      std::fputs(version_line().c_str(), stdout);
      return ParseResult{0};
    }
    if (a == "--") {  // end of options; llmp has no positionals
      if (i + 1 < argc)
        return ParseResult{"unexpected argument: " + quoted(argv[i + 1]) +
                           " (llmp takes only --options)"};
      continue;
    }
    if (a.size() < 2 || a[0] != '-' || a[1] != '-')
      return ParseResult{"unexpected argument: " + quoted(a) +
                         " (llmp takes only --options; see --help)"};

    // --key value or --key=value
    std::string_view key = a;
    std::string_view val;
    bool have_val = false;
    const size_t eq = a.find('=');
    if (eq != std::string_view::npos) {
      key = a.substr(0, eq);
      val = a.substr(eq + 1);
      have_val = true;
    }
    auto take = [&](std::string_view& out) -> bool {
      if (have_val) {
        out = val;
        return true;
      }
      // The next token is only consumed as a value when it is not itself an
      // option — "--log-file --log-json" must report a missing value, not
      // swallow the flag.
      if (i + 1 < argc && argv[i + 1] != nullptr &&
          !(argv[i + 1][0] == '-' && argv[i + 1][1] == '-')) {
        out = argv[++i];
        return true;
      }
      return false;
    };
    const std::string k(key);

    // ---- value flags ----
    if (k == "--host") {
      if (!take(val)) return ParseResult{"missing value for --host"};
      if (val.empty()) return ParseResult{"--host must not be empty"};
      o.listen_host = std::string(val);
    } else if (k == "--port") {
      if (!take(val)) return ParseResult{"missing value for --port"};
      uint64_t p = 0;
      if (!parse_u64(val, p) || p > 65535)
        return ParseResult{"invalid value for --port: " + quoted(val) +
                           " (expected 0-65535; 0 = ephemeral)"};
      o.listen_port = static_cast<uint16_t>(p);
    } else if (k == "--backend") {
      if (!take(val)) return ParseResult{"missing value for --backend"};
      const std::string err = parse_backend_into(val, o);
      if (!err.empty()) return ParseResult{"invalid --backend spec: " + err};
    } else if (k == "--api-key") {
      if (!take(val)) return ParseResult{"missing value for --api-key"};
      if (!warned_api_key_deprecation) {
        warned_api_key_deprecation = true;
        std::fprintf(stderr,
                     "llmp: warning: --api-key is deprecated and exposes the key "
                     "in the process list (ps); set $LLMP_API_KEY instead\n");
      }
      o.api_keys.emplace_back(val);
    } else if (k == "--max-clients") {
      if (!take(val)) return ParseResult{"missing value for --max-clients"};
      uint64_t n = 0;
      if (!parse_u64(val, n) || n > 0x7FFFFFFFull)
        return ParseResult{"invalid value for --max-clients: " + quoted(val)};
      o.max_clients = static_cast<int>(n);
    } else if (k == "--client-idle-timeout" || k == "--queue-timeout" ||
               k == "--cache-reserve" || k == "--session-ttl" ||
               k == "--health-interval" || k == "--offline-probe-interval" ||
               k == "--probe-timeout" || k == "--idle-conn-reap" ||
               k == "--connect-timeout" || k == "--tick-interval" ||
               k == "--status-interval" || k == "--state-save-interval" ||
               k == "--ui-interval" || k == "--ui-stream-max-age" ||
               k == "--ui-slots-interval" ||
               k == "--ui-backend-metrics-interval" ||
               k == "--stat-ttl" || k == "--tune-half-life" ||
               k == "--probe-interval" || k == "--migrate-dwell" ||
               k == "--migrate-cooldown") {
      if (!take(val)) return ParseResult{"missing value for " + k};
      Duration d;
      if (!parse_duration(val, d))
        return ParseResult{"invalid duration for " + k + ": " + quoted(val) +
                           " (accepts e.g. 120, 0.2, 1.5s, 5m, inf)"};
      if (k == "--queue-timeout") o.queue_timeout = d;
      else if (k == "--cache-reserve") o.cache_reserve = d;
      else if (k == "--session-ttl") o.session_ttl = d;
      else if (k == "--health-interval") o.health_interval = d;
      else if (k == "--offline-probe-interval") o.offline_probe_interval = d;
      else if (k == "--probe-timeout") o.probe_timeout = d;
      else if (k == "--idle-conn-reap") o.idle_conn_reap = d;
      else if (k == "--connect-timeout") o.connect_timeout = d;
      else if (k == "--tick-interval") o.tick_interval = d;
      else if (k == "--status-interval") o.status_interval = d;
      else if (k == "--state-save-interval") o.state_save_interval = d;
      else if (k == "--stat-ttl") o.stat_ttl = d;
      else if (k == "--tune-half-life") o.tune_half_life = d;
      else if (k == "--probe-interval") o.probe_interval = d;
      else if (k == "--migrate-dwell") o.migrate_dwell = d;
      else if (k == "--migrate-cooldown") o.migrate_cooldown = d;
      else if (k == "--ui-interval") o.ui_interval = d;
      else if (k == "--ui-stream-max-age") o.ui_stream_max_age = d;
      else if (k == "--ui-slots-interval") o.ui_slots_interval = d;
      else if (k == "--ui-backend-metrics-interval")
        o.ui_backend_metrics_interval = d;
      else o.client_idle_timeout = d;
    } else if (k == "--bound-full-policy") {
      if (!take(val)) return ParseResult{"missing value for --bound-full-policy"};
      if (iequals(val, "wait")) o.bound_full_policy = BoundFullPolicy::Wait;
      else if (iequals(val, "spill")) o.bound_full_policy = BoundFullPolicy::Spill;
      else if (iequals(val, "reject")) o.bound_full_policy = BoundFullPolicy::Reject;
      else
        return ParseResult{"invalid value for --bound-full-policy: " + quoted(val) +
                           " (expected wait|spill|reject)"};
    } else if (k == "--max-bindings") {
      if (!take(val)) return ParseResult{"missing value for --max-bindings"};
      uint64_t n = 0;
      if (!parse_u64(val, n))
        return ParseResult{"invalid value for --max-bindings: " + quoted(val)};
      o.max_bindings = static_cast<size_t>(n);
    } else if (k == "--prefix-block") {
      if (!take(val)) return ParseResult{"missing value for --prefix-block"};
      uint64_t n = 0;
      if (!parse_u64(val, n))
        return ParseResult{"invalid value for --prefix-block: " + quoted(val)};
      o.prefix_block = static_cast<size_t>(n);
    } else if (k == "--warm-penalty") {
      if (!take(val)) return ParseResult{"missing value for --warm-penalty"};
      if (val.empty() || val.size() > 64)
        return ParseResult{"invalid value for --warm-penalty: " + quoted(val)};
      const std::string vs(val);
      char* end = nullptr;
      const double d = std::strtod(vs.c_str(), &end);
      if (end != vs.c_str() + vs.size() || !std::isfinite(d) || d < 0.0)
        return ParseResult{"invalid value for --warm-penalty: " + quoted(val) +
                           " (expected a finite multiplier >= 0)"};
      o.warm_penalty = d;
    } else if (k == "--retries") {
      if (!take(val)) return ParseResult{"missing value for --retries"};
      uint64_t n = 0;
      if (!parse_u64(val, n) || n > 0x7FFFFFFFull)
        return ParseResult{"invalid value for --retries: " + quoted(val)};
      o.retries = static_cast<int>(n);  // >= 1 enforced by validate()
    } else if (k == "--max-body-bytes") {
      if (!take(val)) return ParseResult{"missing value for --max-body-bytes"};
      uint64_t n = 0;
      if (!parse_size(val, n))
        return ParseResult{"invalid size for --max-body-bytes: " + quoted(val) +
                           " (accepts e.g. 1024, 64M)"};
      o.max_body_bytes = static_cast<size_t>(n);
    } else if (k == "--log-level") {
      if (!take(val)) return ParseResult{"missing value for --log-level"};
      const auto lvl = parse_log_level(val);
      if (!lvl)
        return ParseResult{"invalid value for --log-level: " + quoted(val) +
                           " (expected error|warn|info|debug|trace)"};
      o.log_level = *lvl;
    } else if (k == "--log-file") {
      if (!take(val)) return ParseResult{"missing value for --log-file"};
      o.log_file = std::string(val);
    } else if (k == "--tune") {
      if (!take(val)) return ParseResult{"missing value for --tune"};
      if (iequals(val, "off")) o.tune = TuneLevel::Off;
      else if (iequals(val, "observe")) o.tune = TuneLevel::Observe;
      else if (iequals(val, "speed")) o.tune = TuneLevel::Speed;
      else if (iequals(val, "load")) o.tune = TuneLevel::Load;
      else if (iequals(val, "cache")) o.tune = TuneLevel::Cache;
      else if (iequals(val, "measured")) o.tune = TuneLevel::Measured;
      else
        return ParseResult{"invalid value for --tune: " + quoted(val) +
                           " (expected off|observe|speed|load|cache|measured)"};
    } else if (k == "--tune-min-samples") {
      if (!take(val)) return ParseResult{"missing value for --tune-min-samples"};
      uint64_t n = 0;
      if (!parse_u64(val, n))
        return ParseResult{"invalid value for --tune-min-samples: " + quoted(val)};
      o.tune_min_samples = n;  // >= 1 enforced by validate()
    } else if (k == "--probe-tokens") {
      if (!take(val)) return ParseResult{"missing value for --probe-tokens"};
      uint64_t n = 0;
      if (!parse_u64(val, n) || n > 0x7FFFFFFFull)
        return ParseResult{"invalid value for --probe-tokens: " + quoted(val)};
      o.probe_tokens = static_cast<int>(n);  // 1-4096 enforced by validate()
    } else if (k == "--migrate-margin") {
      if (!take(val)) return ParseResult{"missing value for --migrate-margin"};
      if (val.empty() || val.size() > 64)
        return ParseResult{"invalid value for --migrate-margin: " + quoted(val)};
      const std::string vs(val);
      char* end = nullptr;
      const double d = std::strtod(vs.c_str(), &end);
      if (end != vs.c_str() + vs.size() || !std::isfinite(d) || d < 0.0)
        return ParseResult{"invalid value for --migrate-margin: " + quoted(val) +
                           " (expected a finite factor >= 0)"};
      o.migrate_margin = d;  // <= 1.0 disables the veto (documented off switch)
    } else if (k == "--state-file") {
      if (!take(val)) return ParseResult{"missing value for --state-file"};
      if (val.empty()) return ParseResult{"--state-file must not be empty"};
      o.state_file = std::string(val);
    } else if (k == "--ui-token") {
      if (!take(val)) return ParseResult{"missing value for --ui-token"};
      // Lexical only: the token is injected into the page's <meta> and echoed
      // into an Authorization header, so it stays inside the subset that needs
      // no escaping anywhere on that round trip. (Empty = mint at startup;
      // validate() bounds the length.)
      if (val.empty()) {
        o.ui_token.clear();
      } else {
        for (const char c : val) {
          const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '_' || c == '-';
          if (!ok)
            return ParseResult{"invalid value for --ui-token: the token must be "
                               "1-128 chars of [A-Za-z0-9_-] (it is embedded in "
                               "the dashboard page and sent as a Bearer token)"};
        }
        o.ui_token = std::string(val);
      }
      saw_ui_token = true;
    } else if (k == "--ui-max-streams") {
      if (!take(val)) return ParseResult{"missing value for --ui-max-streams"};
      uint64_t n = 0;
      if (!parse_u64(val, n) || n > 0x7FFFFFFFull)
        return ParseResult{"invalid value for --ui-max-streams: " + quoted(val)};
      o.ui_max_streams = static_cast<int>(n);  // >= 1 enforced by validate()
    } else if (k == "--erase-on-evict" || k == "--log-json" ||
               k == "--no-request-log" || k == "--no-backend-header" ||
               k == "--no-warm-penalty" || k == "--persist-bindings" ||
               k == "--no-ui" || k == "--ui-slots" || k == "--no-ui-slots" ||
               k == "--ui-backend-metrics" || k == "--no-ui-backend-metrics") {
      if (have_val)
        return ParseResult{k + " takes no value (got " + quoted(val) + ")"};
      if (k == "--erase-on-evict") o.erase_on_evict = true;
      else if (k == "--log-json") o.log_json = true;
      else if (k == "--no-request-log") o.request_log = false;
      else if (k == "--no-backend-header") o.send_backend_header = false;
      else if (k == "--no-warm-penalty") o.warm_penalty_enabled = false;
      else if (k == "--no-ui") o.ui = false;
      else if (k == "--ui-slots") o.ui_slots = true;
      else if (k == "--no-ui-slots") o.ui_slots = false;
      else if (k == "--ui-backend-metrics") o.ui_backend_metrics = true;
      else if (k == "--no-ui-backend-metrics") o.ui_backend_metrics = false;
      else o.persist_bindings = true;
    } else {
      return ParseResult{"unknown option: " + quoted(a) + " (try --help)"};
    }
  }

  // $LLMP_API_KEY is the preferred, `ps`-invisible source of the Bearer key.
  // defaults < env < flags: the env value adds to any keys already gathered
  // from --api-key; unset/empty adds nothing (open proxy only when neither
  // source supplies a key).
  if (const char* env_key = std::getenv("LLMP_API_KEY");
      env_key != nullptr && env_key[0] != '\0')
    o.api_keys.emplace_back(env_key);

  // $LLMP_UI_TOKEN is the same idea for the dashboard credential. It is a
  // single value rather than a set, so an explicit --ui-token wins (defaults <
  // env < flag); an env value that fails the lexical rule is reported the same
  // way a bad flag value is, never silently dropped.
  if (!saw_ui_token) {
    if (const char* env_tok = std::getenv("LLMP_UI_TOKEN");
        env_tok != nullptr && env_tok[0] != '\0') {
      std::string tok(env_tok);
      bool lexical = tok.size() <= 128;
      for (const char c : tok)
        lexical = lexical && ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                              (c >= '0' && c <= '9') || c == '_' || c == '-');
      if (!lexical)
        return ParseResult{"invalid $LLMP_UI_TOKEN: the token must be 1-128 "
                           "chars of [A-Za-z0-9_-]"};
      o.ui_token = std::move(tok);
    }
  }

  return ParseResult{std::move(o)};
}

}  // namespace llmp::util

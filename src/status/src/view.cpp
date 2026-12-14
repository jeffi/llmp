#include <llmp/status/view.hpp>

#include "status_internal.hpp"

#include <llmp/json/json.hpp>
#include <llmp/util/log.hpp>
#include <llmp/util/time.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>
#include <variant>

namespace llmp::status {

// ---------------------------------------------------------------- sink ----
// stderr identity is the contract (status.md §3); the sink resolves stderr
// per write so tests may freopen/dup2 capture and app may redirect. One
// whole-string fwrite — concurrent lines never interleave, no tear
// (same discipline as util/log.cpp).
void sink_write(const std::string& data) {
  if (!data.empty()) std::fwrite(data.data(), 1, data.size(), stderr);
}
void sink_flush() { std::fflush(stderr); }

namespace {

// The since-start ledger (§5.3, v0.3 dashboard): exact counts, because Done is
// exactly one event per request (pipeline §7.3) and the prompt/cache numbers are
// the upstream's own timings rather than anything llmp estimated. The two
// derived figures carry -1 when there is nothing to derive them from, so a
// backend that never reported a timing renders as UNKNOWN, never as 0% cached
// or 0s to first byte.
json::Value totals_json(const Totals& t) {
  json::Value v = json::Value::object();
  v["requests"] = json::Value(static_cast<int64_t>(t.requests));
  v["requests_timed"] = json::Value(static_cast<int64_t>(t.requests_timed));
  v["tokens_in"] = json::Value(static_cast<int64_t>(t.tokens_in));
  v["tokens_out"] = json::Value(static_cast<int64_t>(t.tokens_out));
  v["tokens_cached"] = json::Value(static_cast<int64_t>(t.tokens_cached));
  v["cache_hit"] = json::Value(t.cache_hit());
  v["head_avg_s"] = json::Value(t.head_avg_s());
  v["usd_priced"] = json::Value(Cost::usd_priced(t));
  v["peak_active"] = json::Value(t.peak_active);
  return v;
}

const char* level_name(util::LogLevel l) {  // same spelling as util/log.cpp
  switch (l) {
    case util::LogLevel::Error: return "error";
    case util::LogLevel::Warn:  return "warn";
    case util::LogLevel::Info:  return "info";
    case util::LogLevel::Debug: return "debug";
    case util::LogLevel::Trace: return "trace";
  }
  return "info";
}

}  // namespace

// ------------------------------------------------------------ formatters ---
std::string wall_hhmmss() {
  // Wall clock is legal in OUTPUT only (llmp-spec §5). util::wall_clock_iso8601
  // yields "YYYY-MM-DDTHH:MM:SSZ" → take the time field.
  const std::string iso = util::wall_clock_iso8601();
  return iso.size() >= 19 ? iso.substr(11, 8) : std::string("00:00:00");
}

std::string fmt_secs(double secs) {
  if (!(secs > 0.0)) secs = 0.0;  // NaN/negative → "0s" (defensive)
  char buf[64];
  std::snprintf(buf, sizeof buf, "%g", std::round(secs * 100.0) / 100.0);
  std::string o(buf);
  o += 's';
  return o;  // 0.84s / 12.3s / 120s — all three §3 spellings
}

std::string fmt_down_duration(util::Duration d) {
  if (d < util::Duration(0)) d = util::Duration(0);
  const auto total = std::chrono::duration_cast<std::chrono::seconds>(d).count();
  char buf[64];
  if (total < 60) return fmt_secs(static_cast<double>(total));
  if (total < 3600) {
    std::snprintf(buf, sizeof buf, "%lldm%02llds",
                  static_cast<long long>(total / 60),
                  static_cast<long long>(total % 60));
  } else {
    std::snprintf(buf, sizeof buf, "%lldh%02lldm",
                  static_cast<long long>(total / 3600),
                  static_cast<long long>((total % 3600) / 60));
  }
  return std::string(buf);
}

std::string trunc8(std::string_view s) {
  constexpr size_t kChars = 8;
  if (s.size() <= kChars) return std::string(s);
  size_t i = 0, n = 0;
  while (i < s.size() && n < kChars) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    size_t len = 1;
    if ((c & 0xE0) == 0xC0) len = 2;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) len = 4;
    if (i + len > s.size()) break;  // malformed tail — stop at boundary
    i += len;
    ++n;
  }
  return std::string(s.substr(0, i));
}

std::string fmt_1dp(double v) {
  if (!std::isfinite(v) || (v < 0.0 && v > -0.05)) v = 0.0;  // no "-0.0"
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.1f", v);
  return std::string(buf);
}

// --------------------------------------------------------------- JSONL -----
// The per-event field mapping, shared by the stderr JSONL record (§3 pinned
// form) and the /stats events[] + SSE frame entries (§5.3). One mapping, two
// envelopes: a new event type must be renderable everywhere at once.
void event_fields(json::Value& o, const StatusEvent& ev) {
  std::visit(
      [&o](const auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, EvBackendState>) {
          o["ev"] = json::Value(std::string("backend"));
          o["name"] = json::Value(e.name);
          o["healthy"] = json::Value(e.healthy);
          o["detail"] = json::Value(e.detail);
        } else if constexpr (std::is_same_v<E, EvRequestStart>) {
          o["ev"] = json::Value(std::string("start"));
          o["session"] = json::Value(e.session);
          o["backend"] = json::Value(e.backend);
          o["kind"] = json::Value(e.kind);
          o["stream"] = json::Value(e.stream);
          o["req_bytes"] = json::Value(static_cast<int64_t>(e.req_bytes));
          // M7.1 placement audit (decision #40): nested object, present ONLY
          // when the measured tier stamped the decision — an unstamped start
          // stays byte-identical to the pre-audit record (the freeze).
          if (!e.tune_via.empty()) {
            json::Value t = json::Value::object();
            t["via"] = json::Value(e.tune_via);
            // Priced, not chosen: the binding was kept, so this row has no
            // rival and no baseline because a keep competed against nothing.
            if (e.tune_keep) t["keep"] = json::Value(true);
            if (!e.tune_runner.empty()) {
              t["runner"] = json::Value(e.tune_runner);
              t["ratio"] = json::Value(e.tune_ratio);
            }
            t["price"] = json::Value(e.tune_price);
            if (e.tune_alt_hint > 0.0) t["alt_hint"] = json::Value(e.tune_alt_hint);
            if (e.tune_alt_rr > 0.0) t["alt_rr"] = json::Value(e.tune_alt_rr);
            if (e.tune_div_hint) t["div_hint"] = json::Value(true);
            if (e.tune_div_rr) t["div_rr"] = json::Value(true);
            o["tune"] = std::move(t);
          }
        } else if constexpr (std::is_same_v<E, EvRequestProgress>) {
          o["ev"] = json::Value(std::string("progress"));
          o["session"] = json::Value(e.session);
          o["backend"] = json::Value(e.backend);
          o["tokens"] = json::Value(static_cast<int64_t>(e.tokens));
        } else if constexpr (std::is_same_v<E, EvRequestDone>) {
          o["ev"] = json::Value(std::string("done"));
          o["session"] = json::Value(e.session);  // FULL session id (§3)
          o["backend"] = json::Value(e.backend);
          o["status"] = json::Value(static_cast<int64_t>(e.status));
          o["ttft_ms"] = json::Value(static_cast<int64_t>(e.ttft.count()));
          o["dur_ms"] = json::Value(static_cast<int64_t>(e.dur.count()));
          o["tokens"] = json::Value(static_cast<int64_t>(e.tokens));
          o["tps"] = json::Value(e.tps);
          o["client_aborted"] = json::Value(e.client_aborted);
          o["upstream_failed"] = json::Value(e.upstream_failed);
          o["retried"] = json::Value(e.retried);
          // C7c raw perf signals (decision #33): the done record IS the
          // PerfModel sample record — upstream timings verbatim (-1 / -1.0 =
          // not reported) + llmp's own active-slot counts at admit/completion.
          o["prompt_n"] = json::Value(e.prompt_n);
          o["prompt_ms"] = json::Value(e.prompt_ms);
          o["cache_n"] = json::Value(e.cache_n);
          o["k_admit"] = json::Value(static_cast<int64_t>(e.k_admit));
          o["k_end"] = json::Value(static_cast<int64_t>(e.k_end));
        } else if constexpr (std::is_same_v<E, EvQueue>) {
          o["ev"] = json::Value(std::string("queue"));
          o["backend"] = json::Value(e.backend);  // "" = global (events.hpp)
          o["depth"] = json::Value(static_cast<int64_t>(e.depth));
        } else if constexpr (std::is_same_v<E, EvQueueTimeout>) {
          o["ev"] = json::Value(std::string("timeout"));
          o["session"] = json::Value(e.session);
          o["backend"] = json::Value(e.backend);
          o["waited_ms"] = json::Value(static_cast<int64_t>(e.waited.count()));
        } else if constexpr (std::is_same_v<E, EvAlert>) {
          o["ev"] = json::Value(std::string("alert"));
          o["code"] = json::Value(e.code);
          o["severity"] = json::Value(std::string(level_name(e.severity)));
          o["detail"] = json::Value(e.detail);
        } else if constexpr (std::is_same_v<E, EvSessionBound>) {
          o["ev"] = json::Value(std::string("bind"));
          o["session"] = json::Value(e.session);
          o["backend"] = json::Value(e.backend);
          o["reason"] = json::Value(e.reason);
        } else if constexpr (std::is_same_v<E, EvSessionEvicted>) {
          o["ev"] = json::Value(std::string("evict"));
          o["session"] = json::Value(e.session);
          o["backend"] = json::Value(e.backend);
          o["reason"] = json::Value(e.reason);
        } else if constexpr (std::is_same_v<E, EvTuneProbe>) {
          o["ev"] = json::Value(std::string("probe"));
          o["backend"] = json::Value(e.backend);
          o["ok"] = json::Value(e.ok);
          if (e.ok) {
            o["tps"] = json::Value(e.tps);
            o["tokens"] = json::Value(e.tokens);
            o["ms"] = json::Value(e.ms);
          } else {
            o["err"] = json::Value(e.err);
          }
        } else if constexpr (std::is_same_v<E, EvTuneTrust>) {
          o["ev"] = json::Value(std::string("trust"));
          o["backend"] = json::Value(e.backend);
          o["trusted"] = json::Value(e.trusted);
          o["n_eff"] = json::Value(e.n_eff);
        } else if constexpr (std::is_same_v<E, EvTuneMigrate>) {
          o["ev"] = json::Value(std::string("migrate"));
          o["session"] = json::Value(e.session);  // FULL id (§3 rule)
          o["from"] = json::Value(e.from);
          o["to"] = json::Value(e.to);
          o["ratio"] = json::Value(e.ratio);
        } else if constexpr (std::is_same_v<E, EvTuneFit>) {
          o["ev"] = json::Value(std::string("fit"));
          o["backend"] = json::Value(e.backend);
          o["fitted"] = json::Value(e.fitted);
          if (e.fitted) {
            o["a1"] = json::Value(e.a1);
            o["a2"] = json::Value(e.a2);
          }
        }
      },
      ev);
}

std::string jsonl_line(std::string_view ts, const StatusEvent& ev) {
  json::Value o = json::Value::object();
  o["ts"] = json::Value(std::string(ts));  // ts/ev first — pinned example
  event_fields(o, ev);
  std::string line = json::dump(o);
  line += '\n';
  return line;
}

// ------------------------------------------------------ ConsoleStatusView ---
namespace {

// Console keyword column is 8 wide (§3: "status  ", "done    ", "backend ",
// "bind    ", "timeout ", "warn    "). All lines carry the "[HH:MM:SS] "
// wall-clock prefix.
void console_event(std::string& out, const std::string& ts, const StatusEvent& ev,
                   bool request_log) {
  std::visit(
      [&](const auto& e) {
        using E = std::decay_t<decltype(e)>;
        std::string line;
        if constexpr (std::is_same_v<E, EvBackendState>) {
          if (e.healthy) {
            line = "backend " + e.name + " UP";
          } else {
            line = "backend " + e.name + " DOWN";
            if (!e.detail.empty()) line += " (" + e.detail + ")";
          }
        } else if constexpr (std::is_same_v<E, EvRequestDone>) {
          if (!request_log) return;  // --no-request-log (§3)
          line = "done    " + trunc8(e.session) + "\u2192" + e.backend + " " +
                 std::to_string(e.status) + " ttft " +
                 fmt_secs(static_cast<double>(e.ttft.count()) / 1000.0) + " dur " +
                 fmt_secs(static_cast<double>(e.dur.count()) / 1000.0) + " tok " +
                 std::to_string(e.tokens) + " tps " + fmt_1dp(e.tps);
        } else if constexpr (std::is_same_v<E, EvSessionBound>) {
          line = "bind    " + trunc8(e.session) + "\u2192" + e.backend + " reason:" +
                 e.reason;
        } else if constexpr (std::is_same_v<E, EvQueueTimeout>) {
          line = "timeout " + trunc8(e.session) +
                 " queue=" + (e.backend.empty() ? std::string("global") : e.backend) +
                 " waited " + fmt_secs(static_cast<double>(e.waited.count()) / 1000.0) +
                 " \u2192 429";
        } else if constexpr (std::is_same_v<E, EvAlert>) {
          // Render at the event's severity; the console shows Error/Warn/Info
          // (no log-level query exists in the frozen View API — Debug/Trace
          // events reach JSONL only).
          if (e.severity > util::LogLevel::Info) return;
          line = "warn    " + e.code;
          if (!e.detail.empty()) line += " " + e.detail;
        } else if constexpr (std::is_same_v<E, EvTuneProbe>) {
          // M7.1 (decision #40): the tuner ASKING is an action the operator
          // should see — at --probe-interval cadence this never floods.
          line = "probe   " + e.backend;
          if (e.ok)
            line += " " + fmt_1dp(e.tps) + " t/s (" + std::to_string(e.tokens) +
                    " tok, " + std::to_string(e.ms) + " ms)";
          else
            line += " FAILED" + (e.err.empty() ? std::string() : " (" + e.err + ")");
        } else if constexpr (std::is_same_v<E, EvTuneTrust>) {
          line = "trust   " + e.backend + (e.trusted ? " up" : " lost") +
                 " (n_eff " + fmt_1dp(e.n_eff) + ")";
        } else if constexpr (std::is_same_v<E, EvTuneMigrate>) {
          line = "migrate " + trunc8(e.session) + " " + e.from + "\u2192" + e.to +
                 " x" + fmt_1dp(e.ratio);
        } else if constexpr (std::is_same_v<E, EvTuneFit>) {
          line = "fit     " + e.backend;
          line += e.fitted ? " a1=" + fmt_1dp(e.a1) + " a2=" + fmt_1dp(e.a2)
                           : std::string(" unfitted (1/k)");
        }
        // EvRequestStart: DEBUG-only per §3 — the v1 console never renders it
        //   (no level query in the frozen View API; JSONL carries it).
        // EvRequestProgress/EvQueue: aggregate surface = the status line.
        // EvSessionEvicted: no §3-pinned line exists — not invented here.
        if (!line.empty()) out += "[" + ts + "] " + line + "\n";
      },
      ev);
}

}  // namespace

ConsoleStatusView::ConsoleStatusView(Config cfg) : cfg_(cfg) {}

void ConsoleStatusView::render(util::TimePoint now, StatusModel& model) {
  const StatusModel::Snapshot s = model.snapshot(now);  // one snapshot/render
  auto evs = model.events_since(last_seq_);
  if (!evs.empty()) last_seq_ = evs.back().seq;

  const std::string ts = wall_hhmmss();
  std::string out;
  for (const auto& ie : evs) console_event(out, ts, ie.ev, cfg_.request_log);

  // Periodic status line: every --status-interval, only when dirty (any live
  // request, queue > 0, or state change since last emission — event lines
  // rendered this tick count as a change). Fully idle → at most one trailing
  // line, then nothing until something changes (§3).
  const bool dirty = !out.empty() || !s.live.empty() || s.queue_depth > 0;
  const bool interval_due =
      first_tick_ || util::is_indefinite(cfg_.status_interval) ||
      (now - last_status_emit_) >= cfg_.status_interval;
  if (cfg_.status_interval > util::Duration(0) && interval_due && dirty) {
    std::string line = "[" + ts + "] status  ";
    for (size_t i = 0; i < s.backends.size(); ++i) {
      const auto& b = s.backends[i];
      if (i != 0) line += " \u00b7 ";
      line += b.name;
      line += b.healthy ? " \u25cf" : " \u25cb";
      line += std::to_string(b.active) + "/" + std::to_string(b.slots);
      if (b.healthy) {
        std::string live_part;
        for (const auto& lr : s.live)
          if (lr.backend == b.name) {
            if (!live_part.empty()) live_part += " | ";
            live_part += trunc8(lr.session) + " " + fmt_1dp(lr.est_tps) +
                         "t/s\u00b7" + std::to_string(lr.tokens) + "t";
          }
        if (!live_part.empty())
          line += " " + fmt_1dp(b.tps_now) + " t/s [" + live_part + "]";
      } else if (b.last_down_since != util::TimePoint{}) {
        line += " DOWN " + fmt_down_duration(
                              std::chrono::duration_cast<util::Duration>(
                                  now - b.last_down_since));  // §3 "2m11s"
      } else {                                                          // "2m11s"
        line += " DOWN";  // down, age unknown (no EvBackendState ever stamped)
      }
    }
    line += " | q:" + std::to_string(s.queue_depth) +
            " bind:" + std::to_string(s.bindings_total) + " clients:" +
            std::to_string(s.clients_active);
    line += "\n";
    out += line;
    last_status_emit_ = now;
  }
  first_tick_ = false;
  sink_write(out);  // whole batch in one write — no tear (§3)
  sink_flush();
}

// ------------------------------------------------------- JsonlEventView -----
void JsonlEventView::render(util::TimePoint /*now*/, StatusModel& model) {
  auto evs = model.events_since(last_seq_);
  if (evs.empty()) return;
  last_seq_ = evs.back().seq;
  const std::string ts = util::wall_clock_iso8601();  // "…Z" full ISO8601 (§3)
  std::string out;
  for (const auto& ie : evs) out += jsonl_line(ts, ie.ev);
  sink_write(out);  // whole batch in one write — no tear
  sink_flush();
}

// ---------------------------------------------------------- render_stats ---
namespace {

json::Value seconds_value(const util::TimePoint& t) {
  return json::Value(std::chrono::duration<double>(t.time_since_epoch()).count());
}

// The frozen json::Value API (json.md §1) exposes NO array-append — elements
// can only come from the parser. Judgment call: arrays are composed via
// dump→concat→parse round-trip (lossless here: dump emits valid compact JSON;
// the parser preserves key order — json.md §2). See report; recommend adding
// json::Value::push_back additively in M3 for core/proxy.
json::Value array_of(const std::vector<json::Value>& elems) {
  std::string text = "[";
  for (size_t i = 0; i < elems.size(); ++i) {
    if (i != 0) text += ',';
    text += json::dump(elems[i]);
  }
  text += ']';
  auto parsed = json::parse(text);
  if (auto* v = std::get_if<json::Value>(&parsed)) return std::move(*v);
  return json::Value::array();  // unreachable: dumps of Values always parse
}

// One final dump→parse canonicalization pass: the json parser collapses
// integral-valued number literals to Int (json.md §2 — the canonical numeric
// spelling). Round-tripping the ROOT (not just arrays) makes every number in
// /stats render canonically and uniformly (25, not 25.0; 2.5 stays 2.5) — a
// pinned-list contract should not leak Double-vs-Int construction accidents.
// Values are numerically identical either way. Factored out because an SSE
// frame is the SAME contract rendered standalone: an event must not serialize
// as "t":5.0 on the wire and "t":5 inside events[].
json::Value canonicalize(json::Value v) {
  auto parsed = json::parse(json::dump(v));
  if (auto* out = std::get_if<json::Value>(&parsed)) return std::move(*out);
  return v;  // unreachable: our own dumps always parse
}

}  // namespace

json::Value render_event(uint64_t seq, util::TimePoint t, const StatusEvent& ev) {
  json::Value o = json::Value::object();
  o["seq"] = json::Value(static_cast<int64_t>(seq));  // the delivery cursor a
                                                      // reader resumes from
  o["t"] = seconds_value(t);                          // arrival, same clock as
                                                      // the envelope "t"
  event_fields(o, ev);
  return canonicalize(std::move(o));  // byte-identical to the same event in
                                      // events[] (see canonicalize)
}

json::Value render_stats(const StatusModel::Snapshot& s, const StatsRequest& req) {
  json::Value root = json::Value::object();

  // ---- envelope (v0.3) ----
  // Every stamp in this document is steady_clock-relative (util::now() is
  // uptime, not Unix time), which is meaningless to a browser until the
  // document says what "now" is: ages are (t - stamp), and wall_t lets the page
  // line that up with its own clock. `schema` is the version a dashboard keys
  // its parsing on, so a later re-shape is an announcement, not a surprise.
  root["schema"] = json::Value(static_cast<int64_t>(1));
  root["t"] = seconds_value(req.now);
  root["wall_t"] = json::Value(req.wall_now);

  if (req.full) {
    json::Value meta = json::Value::object();
    meta["version"] = json::Value(req.meta.version);
    meta["build"] = json::Value(req.meta.build);
    meta["listen"] = json::Value(req.meta.listen);
    meta["tune"] = json::Value(req.meta.tune);
    const auto up = req.now - req.meta.started;
    meta["uptime_s"] = json::Value(
        std::max(0.0, std::chrono::duration<double>(up).count()));
    meta["ui"] = json::Value(req.meta.ui);
    meta["ui_slots"] = json::Value(req.meta.ui_slots);
    meta["ui_interval_s"] = json::Value(req.meta.ui_interval_s);
    meta["ui_slots_interval_s"] = json::Value(req.meta.ui_slots_interval_s);
    // The /metrics tier as a pair — flag then cadence, the shape the two
    // tiers above it already have (§5.3).
    meta["ui_backend_metrics"] = json::Value(req.meta.ui_backend_metrics);
    meta["ui_backend_metrics_interval_s"] =
        json::Value(req.meta.ui_backend_metrics_interval_s);
    // Every usd_priced in this document is those three numbers and nothing
    // else (aggregate.hpp). Sent with the identity because a dollar figure
    // without its rates is not a fact anyone can check.
    json::Value cost = json::Value::object();
    cost["usd_per_m_prompt"] = json::Value(Cost::kUsdPerMPrompt);
    cost["usd_per_m_completion"] = json::Value(Cost::kUsdPerMCompletion);
    cost["usd_per_m_cache_read"] = json::Value(Cost::kUsdPerMCacheRead);
    cost["basis"] = json::Value(std::string(Cost::kBasis));
    meta["cost"] = std::move(cost);
    root["meta"] = std::move(meta);
  }

  std::vector<json::Value> backends;
  for (const auto& b : s.backends) {
    json::Value e = json::Value::object();
    e["name"] = json::Value(b.name);
    e["url"] = json::Value(b.url);
    e["slots"] = json::Value(static_cast<int64_t>(b.slots));
    e["active"] = json::Value(static_cast<int64_t>(b.active));
    e["queued"] = json::Value(static_cast<int64_t>(b.queued));
    e["healthy"] = json::Value(b.healthy);
    e["warm_holder"] = json::Value(b.warm_holder);
    e["last_error"] = json::Value(b.last_error);
    // §5.3 names this down_since; model.hpp pins epoch-while-up → always a
    // NUMBER (seconds of the stamp; 0 = epoch = up) — uniform type in the
    // pinned field list, no string/number mix.
    e["down_since"] = seconds_value(b.last_down_since);
    e["tps_now"] = json::Value(b.tps_now);
    e["tok_per_s_ewma"] = json::Value(b.tok_per_s_ewma);
    // Load (§5.3, v0.3). tps_now is a SUM OF PER-REQUEST ESTIMATES, so it steps
    // every time a request starts or finishes — that is the spikiness a reader
    // sees. These are the backend's own arrival rate through exponential windows
    // (status/aggregate.hpp): the 1-minute number cannot be moved by one
    // request, and tps_peak counts whole one-second buckets, not samples.
    e["tps_smooth"] = json::Value(b.rate.smooth);
    // The MEASURED 15 seconds beside the 15-second KERNEL: counted from whole
    // second buckets, so it is 0 once the fleet has been quiet for a window
    // instead of asymptotic (§5.3, aggregate.hpp::win). The name says seconds —
    // tps_15m two lines below is the 15-MINUTE load average.
    e["tps_15s"] = json::Value(b.rate.win15);
    e["tps_1m"] = json::Value(b.rate.m1);
    e["tps_5m"] = json::Value(b.rate.m5);
    e["tps_15m"] = json::Value(b.rate.m15);
    e["tps_peak"] = json::Value(b.rate.peak);
    e["erase_count"] = json::Value(static_cast<int64_t>(b.erase_count));
    e["oldest_lease_age_s"] = json::Value(b.oldest_lease_age_s);
    // KV slot detail (§5.3, v0.3). `slots_state` is ALWAYS a string from the
    // fixed vocabulary, including for builds that never poll: a reader must be
    // able to explain an empty panel without special-casing absent fields.
    // The rows themselves only appear when there are rows.
    e["slots_state"] = json::Value(b.slots_state);
    e["slots_age_s"] = json::Value(b.slots_age_s);
    e["slots_note"] = json::Value(b.slots_note);
    if (!b.slots_detail.empty()) {
      std::vector<json::Value> rows;
      rows.reserve(b.slots_detail.size());
      for (const StatusModel::SlotSnap& sl : b.slots_detail) {
        json::Value r = json::Value::object();
        r["id"] = json::Value(sl.id);
        r["state"] = json::Value(sl.state);
        // Emitted ONLY when true: "absent" means this state word came from a
        // vocabulary that sees the whole request (modern `state`), and a
        // false here would be the same statement wearing a field. When true,
        // "processing" means PRE-FILLING and "idle" only means "not
        // prefilling" — decoding slots read idle (§2 llamacpp.md).
        if (sl.prefill_only) r["prefill_only"] = json::Value(true);
        r["n_ctx"] = json::Value(sl.n_ctx);
        r["n_prompt"] = json::Value(sl.n_prompt);
        // -1 is the "backend did not say" sentinel from Adapter (n_prompt
        // carries the same one) — kept as a NUMBER rather than dropped so the
        // panel draws an unknown bar instead of a zero-filled one (a full cache
        // and an unreported one are not the same news).
        r["n_cache"] = json::Value(sl.n_cache);
        r["n_predict"] = json::Value(sl.n_predict);
        r["cache_prompt"] = json::Value(sl.cache_prompt);
        rows.push_back(std::move(r));
      }
      e["slots_detail"] = array_of(rows);
    }
    // Backend identity (§5.3, v0.4). `props_state` is ALWAYS a string from the
    // fixed ladder (pending|unsupported|unavailable|ok), same contract as
    // slots_state: the page explains an absent fingerprint without special-
    // casing missing fields. The `props` object appears only when the read
    // produced a fact — a backend that answered 200 with an empty object is
    // "said nothing", which the page states, and a stock server that 404s has
    // no object to carry. Numbers keep the -1 "not said" sentinel so one type
    // reaches the reader either way.
    e["props_state"] = json::Value(b.props_state);
    e["props_age_s"] = json::Value(b.props_age_s);
    e["props_note"] = json::Value(b.props_note);
    if (b.props.present()) {
      json::Value p = json::Value::object();
      p["build_info"] = json::Value(b.props.build_info);
      p["model_alias"] = json::Value(b.props.model_alias);
      p["total_slots"] = json::Value(b.props.total_slots);
      p["n_ctx"] = json::Value(b.props.n_ctx);
      p["vision"] = json::Value(b.props.vision);
      p["sleeping"] = json::Value(b.props.sleeping);
      e["props"] = std::move(p);
    }
    // Backend scoreboard (§5.3, v0.4, --ui-backend-metrics). The trio is
    // always rendered — `off` is a state the page explains, not an absence —
    // and the `metrics` object appears only when a read produced a fact.
    // The numbers are the BACKEND's: `reused` is its KV reuse, not llmp's
    // cache_hit; `live_state` is its own word about itself, which some
    // vendors answer even when every slot they report says idle. -1 keeps
    // meaning "not said".
    e["metrics_state"] = json::Value(b.metrics_state);
    e["metrics_age_s"] = json::Value(b.metrics_age_s);
    e["metrics_note"] = json::Value(b.metrics_note);
    if (b.metrics.present()) {
      json::Value m = json::Value::object();
      m["live_state"] = json::Value(b.metrics.live_state);
      m["live_queued"] = json::Value(b.metrics.live_queued);
      m["live_running"] = json::Value(b.metrics.live_running);
      m["live_waiting"] = json::Value(b.metrics.live_waiting);
      m["live_admitting"] = json::Value(b.metrics.live_admitting);
      m["live_outside_slots"] = json::Value(b.metrics.live_outside_slots);
      m["live_tok_s"] = json::Value(b.metrics.live_tok_s);
      m["requests"] = json::Value(b.metrics.requests);
      m["prompt_tokens"] = json::Value(b.metrics.prompt_tokens);
      m["reused"] = json::Value(b.metrics.reused);
      m["output_tokens"] = json::Value(b.metrics.output_tokens);
      m["prompt_ms"] = json::Value(b.metrics.prompt_ms);
      m["decode_ms"] = json::Value(b.metrics.decode_ms);
      m["conv_requests_reused"] = json::Value(b.metrics.conv_requests_reused);
      m["conv_reused_tokens"] = json::Value(b.metrics.conv_reused_tokens);
      m["conv_parks"] = json::Value(b.metrics.conv_parks);
      m["conv_restores"] = json::Value(b.metrics.conv_restores);
      m["conv_evictions"] = json::Value(b.metrics.conv_evictions);
      m["conv_bytes"] = json::Value(b.metrics.conv_bytes);
      m["conv_budget_mib"] = json::Value(b.metrics.conv_budget_mib);
      e["metrics"] = std::move(m);
    }
    // M7 idle probe ledger (§7.1): the measured tier's synthetic solo
    // decodes. ABSENT until the first attempt — a backends[] row for a
    // gateway that never probes renders exactly as it did pre-v0.5.
    if (b.probing_requests > 0) {
      json::Value p = json::Value::object();
      p["requests"] = json::Value(static_cast<int64_t>(b.probing_requests));
      p["ok"] = json::Value(static_cast<int64_t>(b.probing_ok));
      p["tokens"] = json::Value(static_cast<int64_t>(b.probing_tokens));
      e["probing"] = std::move(p);
    }
    e["totals"] = totals_json(b.totals);
    backends.push_back(std::move(e));
  }
  root["backends"] = array_of(backends);

  // totals (§5.3 pinned): {bindings, queue_depth, requests_in_flight,
  // clients_active, queued_oldest_age_s}
  root["bindings"] = json::Value(static_cast<int64_t>(s.bindings_total));
  root["queue_depth"] = json::Value(static_cast<int64_t>(s.queue_depth));
  root["requests_in_flight"] = json::Value(static_cast<int64_t>(s.in_flight));
  root["clients_active"] = json::Value(static_cast<int64_t>(s.clients_active));
  root["queued_oldest_age_s"] = json::Value(s.queued_oldest_age_s);

  // Fleet-wide load and ledger (§5.3, v0.3), deliberately above the ?view=core
  // cut: an SSE tick frame re-sends exactly what moves, and these move every
  // second. tps_now is the sum of the backends' (that is what it means); the
  // windows come from the fleet's own meter, so tps_peak is the fleet's busiest
  // SECOND rather than a sum of per-backend peaks (model.cpp).
  {
    json::Value f = json::Value::object();
    double sum_now = 0.0;
    for (const auto& b : s.backends) sum_now += b.tps_now;
    f["tps_now"] = json::Value(sum_now);
    f["tps_smooth"] = json::Value(s.fleet_rate.smooth);
    f["tps_15s"] = json::Value(s.fleet_rate.win15);  // see backends[] above
    f["tps_1m"] = json::Value(s.fleet_rate.m1);
    f["tps_5m"] = json::Value(s.fleet_rate.m5);
    f["tps_15m"] = json::Value(s.fleet_rate.m15);
    f["tps_peak"] = json::Value(s.fleet_rate.peak);
    f["totals"] = totals_json(s.fleet_totals);
    root["fleet"] = std::move(f);
  }

  // ---- the live rows: the in-flight list the console always had and /stats
  // never did. Full session ids (§3: only the console truncates), ordered by
  // arrival, ages relative to the envelope "t".
  std::vector<json::Value> live;
  for (const auto& lr : s.live) {
    json::Value e = json::Value::object();
    e["session"] = json::Value(lr.session);
    e["backend"] = json::Value(lr.backend);
    e["kind"] = json::Value(lr.kind);
    e["stream"] = json::Value(lr.stream);
    e["t_start"] = seconds_value(lr.start);
    e["t_last"] = seconds_value(lr.last_progress);
    e["tokens"] = json::Value(static_cast<int64_t>(lr.tokens));
    e["req_bytes"] = json::Value(static_cast<int64_t>(lr.req_bytes));
    e["est_tps"] = json::Value(lr.est_tps);
    live.push_back(std::move(e));
  }
  root["live"] = array_of(live);

  // ?view=core stops here: backends + totals + live are everything that moves
  // between two ticks, which is what an SSE tick frame re-sends. The rest is
  // history and identity, sent on the full snapshot only.
  if (req.full) {
    std::vector<json::Value> bview;
    for (const auto& bd : s.bindings) {
      json::Value e = json::Value::object();
      e["session"] = json::Value(bd.session);
      e["backend"] = json::Value(bd.backend);
      e["depth"] = json::Value(static_cast<int64_t>(bd.depth));
      e["last_seen"] = seconds_value(bd.last_seen);
      bview.push_back(std::move(e));
    }
    root["bindings_view"] = array_of(bview);

    std::vector<json::Value> recent;
    for (const auto& r : s.recent) {
      json::Value e = json::Value::object();
      e["t_start"] = seconds_value(r.t_start);
      e["t_head"] = seconds_value(r.t_head);
      e["t_first_token"] = seconds_value(r.t_first_token);
      e["t_end"] = seconds_value(r.t_end);
      e["session"] = json::Value(r.session);
      e["backend"] = json::Value(r.backend);
      e["req_bytes"] = json::Value(static_cast<int64_t>(r.req_bytes));
      e["resp_bytes"] = json::Value(static_cast<int64_t>(r.resp_bytes));
      e["sse_events"] = json::Value(static_cast<int64_t>(r.sse_events));
      e["status"] = json::Value(static_cast<int64_t>(r.status));
      e["client_aborted"] = json::Value(r.client_aborted);
      e["upstream_failed"] = json::Value(r.upstream_failed);
      e["retried"] = json::Value(r.retried);
      // tps: model.hpp Record pins the field; §5.3's "Derived … est_tok_per_s"
      // arrives VERBATIM from the record — proxy resolves it preferring
      // llama.cpp timings.predicted_per_second (status.md §4); status does NOT
      // re-derive from its lossy sse/(t_end−t_first_token) pair.
      e["tps"] = json::Value(r.tps);
      recent.push_back(std::move(e));
    }
    root["recent"] = array_of(recent);

    // The delivery ring the reader is catching up on, oldest first, in the
    // JSONL field shape plus seq/t (§12: "the event schema is the contract").
    // The reader's own cursor plus seq tells it whether the ring wrapped under
    // it (a gap means "re-baseline from this document", not "trust the diff").
    std::vector<json::Value> events;
    events.reserve(req.events.size());
    for (const auto& ie : req.events)
      events.push_back(render_event(ie.seq, ie.t, ie.ev));
    root["events"] = array_of(events);
  }

  // What this server will honor beyond reading. Empty in v0.3: the dashboard is
  // monitor-only, and publishing the list (rather than letting the page guess)
  // is what lets an admin control appear without a page that 405s.
  root["capabilities"] = json::Value::array();

  return canonicalize(std::move(root));
}

}  // namespace llmp::status

#pragma once
#include <cstdint>
#include <string>

#include <llmp/json/json.hpp>
#include <llmp/status/model.hpp>
#include <llmp/util/time.hpp>

namespace llmp::status {

class View {
 public:
  virtual ~View() = default;
  virtual void render(util::TimePoint, StatusModel&) = 0;  // on view thread
};

class ConsoleStatusView : public View {
 public:
  struct Config { util::Duration status_interval; bool request_log; };
  // NOTE(m0): spec shows "..." past Config; minimal ctor taking it.
  explicit ConsoleStatusView(Config);
  void render(util::TimePoint, StatusModel&) override;
  // emits the periodic status line + transition/done lines (format §3)

 private:
  // NOTE(m0): the stub stored nothing; render() is per-event exactly-once,
  // so the view needs its own cursor/emit bookkeeping (private storage
  // only — public signatures unchanged).
  Config cfg_;
  uint64_t last_seq_ = 0;             // event delivery cursor (model ring)
  util::TimePoint last_status_emit_{};
  bool first_tick_ = true;
};

class JsonlEventView : public View {            // one JSON object per event
 public:
  void render(util::TimePoint, StatusModel&) override;

 private:
  uint64_t last_seq_ = 0;                       // event delivery cursor
};

// ---- the GET /stats document (llmp-spec §5.3) -----------------------------
// Display-only values only the app knows: status must not reach for build
// metadata or Options, so the renderer is handed them.
struct StatsMeta {
  std::string version;              // llmp --version
  std::string build;                // build type
  std::string listen;               // "host:port" actually bound
  std::string tune;                 // off|observe|speed|load|cache|measured
  util::TimePoint started{};        // uptime_s = now - started
  bool ui = false;                  // dashboard routes served
  bool ui_slots = false;            // llama-server /slots polling enabled
  double ui_interval_s = 0.0;       // stream tick cadence
  // The KV poll's cadence, separate from the tick above: a panel that says "read
  // 9s ago" is only interpretable against the interval it should have been read
  // on, and --ui-slots-interval is an operator knob, so the page cannot assume 2.
  double ui_slots_interval_s = 0.0;
  // The /metrics tier (v0.4): the flag ships OFF, and a page that silently
  // omits the scoreboard line would read like the backends have nothing
  // to say. meta says the polling was never asked for; metrics_state says it
  // per backend, and this says it for the build.
  bool ui_backend_metrics = false;
  double ui_backend_metrics_interval_s = 0.0;
};

// What the caller asked for. Time arrives injected (00-infra §1.1): the
// renderer reads NO clock, so a golden can pin the whole document byte-for-
// byte, envelope and uptime included.
struct StatsRequest {
  util::TimePoint now{};            // rendered as "t" (steady_clock seconds)
  double wall_now = 0.0;            // rendered as "wall_t" (Unix epoch seconds)
  StatsMeta meta;
  // Per-event ring already read from the model (status.md §4 keeps the event
  // stream a separate read path from converged state, so the renderer takes it
  // as given instead of locking the model a second time). Rendered when
  // `full`, as the JSONL records plus their delivery "seq".
  std::vector<StatusModel::IndexedEvent> events;
  bool full = true;  // false (?view=core, and every SSE tick frame) → omit
                     // the meta/recent/events sections: the volatile subset only
};

json::Value render_stats(const StatusModel::Snapshot&,
                         const StatsRequest&);              // the whole document
json::Value render_event(uint64_t seq, util::TimePoint t,
                         const StatusEvent&);               // one events[] /
                                                            // SSE frame entry

}  // namespace llmp::status

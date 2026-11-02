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

json::Value render_stats(const StatusModel::Snapshot&);  // GET /stats body,
                                                          // llmp-spec §5.3 shape

}  // namespace llmp::status

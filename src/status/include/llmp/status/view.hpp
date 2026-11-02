#pragma once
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
};

class JsonlEventView : public View {            // one JSON object per event
 public:
  void render(util::TimePoint, StatusModel&) override;
};

json::Value render_stats(const StatusModel::Snapshot&);  // GET /stats body,
                                                          // llmp-spec §5.3 shape

}  // namespace llmp::status

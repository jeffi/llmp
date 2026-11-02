#include <llmp/status/view.hpp>

#include <stdexcept>

namespace llmp::status {

ConsoleStatusView::ConsoleStatusView(Config /*cfg*/) {}
void ConsoleStatusView::render(util::TimePoint /*now*/, StatusModel& /*model*/) {
  throw std::logic_error("unimplemented: llmp::status::ConsoleStatusView::render");
}
void JsonlEventView::render(util::TimePoint /*now*/, StatusModel& /*model*/) {
  throw std::logic_error("unimplemented: llmp::status::JsonlEventView::render");
}
json::Value render_stats(const StatusModel::Snapshot& /*snap*/) {
  throw std::logic_error("unimplemented: llmp::status::render_stats");
}

}  // namespace llmp::status

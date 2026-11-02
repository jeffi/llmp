#include <llmp/status/model.hpp>

#include <stdexcept>
#include <utility>

namespace llmp::status {

void StatusModel::emit(const StatusEvent& /*ev*/) {
  throw std::logic_error("unimplemented: llmp::status::StatusModel::emit");
}
StatusModel::Snapshot StatusModel::snapshot(util::TimePoint /*now*/) const {
  throw std::logic_error("unimplemented: llmp::status::StatusModel::snapshot");
}
void StatusModel::set_pull_gauges(std::function<void(Snapshot&)> f) {
  pull_gauges_ = std::move(f);
}

}  // namespace llmp::status

#include <llmp/status/viewthread.hpp>

#include <stdexcept>
#include <utility>

namespace llmp::status {

ViewThread::ViewThread(StatusModel& /*model*/,
                       std::vector<std::unique_ptr<View>> /*views*/,
                       util::Duration /*tick*/, std::atomic<bool>& /*stop*/) {}

void ViewThread::start() {
  throw std::logic_error("unimplemented: llmp::status::ViewThread::start");
}
void ViewThread::join() {
  throw std::logic_error("unimplemented: llmp::status::ViewThread::join");
}

}  // namespace llmp::status

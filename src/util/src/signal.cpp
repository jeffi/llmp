#include <llmp/util/signal.hpp>

#include <stdexcept>

namespace llmp::util {

void install_signal_handlers() {
  throw std::logic_error("unimplemented: llmp::util::install_signal_handlers");
}
std::atomic<bool>& stop_requested() {
  static std::atomic<bool> flag{false};
  return flag;
}
int wakeup_fd() { return -1; }  // M0 default: no wakeup pipe installed

}  // namespace llmp::util

#pragma once
#include <atomic>

namespace llmp::util {

// Install SIGINT/SIGTERM handlers setting an atomic flag + wakeup pipe fd.
// NOTE(m0): util.md §1 describes this install action in prose but pins only
// the two accessors below; name chosen here until amended.
void install_signal_handlers();

std::atomic<bool>& stop_requested();
int wakeup_fd();

}  // namespace llmp::util

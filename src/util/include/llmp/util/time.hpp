#pragma once
#include <chrono>
#include <string>

namespace llmp::util {

using TimePoint = std::chrono::steady_clock::time_point;
using Duration  = std::chrono::milliseconds;

Duration indefinite();                    // sentinel: -1ms
bool     is_indefinite(Duration);
TimePoint now();                          // the only clock read; everywhere else time
                                          // is injected (testability)
std::string wall_clock_iso8601();         // for logs/stats output

}  // namespace llmp::util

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

// Unix epoch seconds, fractional. The ONLY way a wire format gets a wall
// clock: TimePoint is steady_clock (uptime-relative), so /stats stamps are
// meaningless to a browser until this accompanies them (llmp-spec §5.3 "t").
double wall_clock_epoch_seconds();

}  // namespace llmp::util

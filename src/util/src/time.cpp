#include <llmp/util/time.hpp>

#include <chrono>
#include <cstdio>
#include <ctime>

namespace llmp::util {

Duration indefinite() { return Duration{-1}; }  // spec-pinned sentinel (00-infra §4)

bool is_indefinite(Duration d) { return d == indefinite(); }

TimePoint now() { return std::chrono::steady_clock::now(); }  // the ONLY
                                                              // steady_clock read
                                                              // in the codebase

std::string wall_clock_iso8601() {
  // Second precision UTC ("Z") — matches the pinned console/JSONL timestamp
  // renders (status.md §3). Consumers wanting finer detail read their own
  // system_clock; this is the shared log/stats spelling.
  const std::time_t secs = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm tmv{};
  ::gmtime_r(&secs, &tmv);
  char buf[32];
  const size_t n = std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tmv);
  return std::string(buf, n);
}

}  // namespace llmp::util

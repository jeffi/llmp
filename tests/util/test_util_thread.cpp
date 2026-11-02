// Concurrency suite (CMake labels *thread* as `concurrency` → runs under
// ThreadSanitizer via scripts/ci.sh --tsan, 10 s watchdog).
// Covers: logger from N threads (L5 serialization), FixedRing per-thread +
// shared-under-caller-lock usage, stop_requested/wakeup_fd semantics.
#include <llmp/test/test.hpp>

#include <llmp/util/log.hpp>
#include <llmp/util/ring.hpp>
#include <llmp/util/signal.hpp>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

using namespace llmp;

namespace {

constexpr int kThreads = 8;

std::string read_file(const std::filesystem::path& p) {
  std::ifstream f(p);
  return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::vector<std::string> lines_of(const std::string& s) {
  std::vector<std::string> out;
  std::istringstream is(s);
  for (std::string ln; std::getline(is, ln);) out.push_back(ln);
  return out;
}

// Read one byte from the non-blocking wakeup pipe. "" when empty.
std::string pipe_read_one(int fd) {
  unsigned char b = 0;
  const ssize_t n = ::read(fd, &b, 1);
  if (n == 1) return std::string(1, static_cast<char>(b));
  return std::string();
}

}  // namespace

// ---- ordering-critical: state BEFORE handlers are installed (runs first) ----
TEST(wakeup_fd_before_install_is_minus_one) {
  CHECK_EQ(util::wakeup_fd(), -1);
  CHECK_FALSE(util::stop_requested().load());
}

TEST(logger_from_n_threads_lines_stay_whole) {
  constexpr int kPer = 250;
  test::TempDir td;
  const auto path = td.path() / "mt.log";
  util::log_init(util::LogLevel::Warn, path.string(), false);
  std::vector<std::thread> ts;
  for (int t = 0; t < kThreads; ++t) {
    ts.emplace_back([t] {
      for (int i = 0; i < 250; ++i)
        util::log(util::LogLevel::Warn, "mt", "w" + std::to_string(t) + "-" + std::to_string(i));
    });
  }
  for (auto& th : ts) th.join();

  const auto lines = lines_of(read_file(path));
  REQUIRE(lines.size() == static_cast<size_t>(kThreads * kPer));
  std::set<std::string> uniq;
  for (const auto& ln : lines) {
    // No tearing: every line carries the full prefix + exactly one message,
    // and starts with the timestamp (nothing interleaved mid-line).
    CHECK_EQ(ln.find("WARN [mt] w"), 21u);
    CHECK_EQ(ln.rfind(']'), 29u);  // single tag close bracket
    CHECK(uniq.insert(ln).second);  // every (thread,seq) emitted whole & once
  }
  CHECK_EQ(uniq.size(), static_cast<size_t>(kThreads * kPer));
}

TEST(logger_from_threads_json_mode) {
  test::TempDir td;
  const auto path = td.path() / "mt.jsonl";
  util::log_init(util::LogLevel::Warn, path.string(), true);
  std::vector<std::thread> ts;
  for (int t = 0; t < kThreads; ++t) {
    ts.emplace_back([t] {
      for (int i = 0; i < 250; ++i)
        util::log(util::LogLevel::Warn, "mtj", "{\"tricky\":" + std::to_string(t) + "}");
    });
  }
  for (auto& th : ts) th.join();

  const auto lines = lines_of(read_file(path));
  REQUIRE(lines.size() == static_cast<size_t>(kThreads * 250));
  for (const auto& ln : lines) {
    CHECK_EQ(ln.front(), '{');  // one JSON object per line even under stress
    CHECK_EQ(ln.back(), '}');
    CHECK_CONTAINS(ln, "\"module\":\"mtj\"");
  }
}

TEST(ring_per_thread_and_shared_under_caller_lock) {
  // FixedRing is NOT itself thread-safe (single-core-lock doctrine: callers
  // synchronize); TSan verifies our usage patterns, not the container.
  constexpr int kPer = 2000;
  std::vector<std::thread> ts;
  std::vector<std::vector<int>> results(static_cast<size_t>(kThreads));
  for (int t = 0; t < kThreads; ++t) {
    ts.emplace_back([t, &results] {
      util::FixedRing<int, 16> local;  // thread-private, zero sharing
      for (int i = 0; i < kPer; ++i) local.push_back(t * 1000000 + i);
      for (const int v : local) results[static_cast<size_t>(t)].push_back(v);
    });
  }
  for (auto& th : ts) th.join();
  for (int t = 0; t < kThreads; ++t) {
    REQUIRE(results[static_cast<size_t>(t)].size() == 16u);
    CHECK_EQ(results[static_cast<size_t>(t)].front(), t * 1000000 + (kPer - 16));
    CHECK_EQ(results[static_cast<size_t>(t)].back(), t * 1000000 + (kPer - 1));
  }

  // Shared ring with caller-side mutex (the status-module usage shape).
  util::FixedRing<int, 64> shared;
  std::mutex mtx;
  std::atomic<int> total{0};
  ts.clear();
  for (int t = 0; t < kThreads; ++t) {
    ts.emplace_back([t, &shared, &mtx, &total] {
      for (int i = 0; i < 250; ++i) {
        std::lock_guard<std::mutex> g(mtx);
        shared.push_back(t * 1000 + i);
        ++total;
      }
    });
  }
  for (auto& th : ts) th.join();
  CHECK_EQ(total.load(), kThreads * 250);
  CHECK(shared.full());
  CHECK_EQ(shared.size(), 64u);
}

// ---- MUST RUN LAST: installs handlers and latches stop_requested ----
TEST(stop_flag_and_wakeup_pipe_semantics) {
  util::install_signal_handlers();
  const int fd = util::wakeup_fd();
  CHECK(fd >= 0);
  CHECK_FALSE(util::stop_requested().load());
  CHECK_EQ(pipe_read_one(fd), "");  // nothing written until a signal arrives

  std::raise(SIGINT);  // handler runs on this thread before raise returns
  CHECK(util::stop_requested().load());
  CHECK_EQ(pipe_read_one(fd), "I");

  std::raise(SIGTERM);  // repeated signals still wake (byte per signal)
  CHECK(util::stop_requested().load());
  CHECK_EQ(pipe_read_one(fd), "T");
  CHECK_EQ(pipe_read_one(fd), "");  // drained; pipe stays non-blocking

  util::install_signal_handlers();  // idempotent re-install
  CHECK_EQ(util::wakeup_fd(), fd);
  CHECK_EQ(pipe_read_one(fd), "");
}

TEST_MAIN()

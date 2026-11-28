// status module — concurrency stress suite (name matches the CMake
// `concurrency` label → also runs under scripts/ci.sh --tsan, where the
// per-test ctest cap is slack-derived — the in-test nets are progress
// stalls, not fixed wall-clock). Companions: test_status_thread.cpp
// (view-thread + snapshot/emit deadlock regression).
//
//  - test_blocking_view_no_stall: test double sleeping 2 s in render (a
//    wedged/flow-controlled stderr, status.md §2) must not stall emit()
//    beyond 50 ms — and the queue must drain fully on stop.
//  - test_emit_storm_consistency: N×M concurrent emit storm — no lost or
//    duplicated deliveries within the bounded ring (gapless seqs); state
//    invariants hold beyond it.
//  - test_fuzz_event_storm: 100k random events (status.md §6) with a
//    concurrent snapshotter and delivery-ring drainer — bounded memory,
//    no deadlock, no crash.
#include <llmp/test/test.hpp>

#include <llmp/status/events.hpp>
#include <llmp/status/model.hpp>
#include <llmp/status/view.hpp>
#include <llmp/status/viewthread.hpp>
#include <llmp/util/time.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace llmp;
using namespace llmp::status;
using llmp::util::Duration;
using llmp::util::TimePoint;

namespace {

class StderrCapture {  // dup2 fd 2 → temp file (see test_status.cpp)
 public:
  StderrCapture() {
    static int counter = 0;
    // getpid(): ctest (and stress loops) can run instances of the SAME binary
    // concurrently, and static counters reset per process — without the pid
    // two processes share the path and O_TRUNC eats each other's captures
    // (Linux -j8 TSan flake: 0 lines where 3 were emitted).
    path_ = (std::filesystem::temp_directory_path() /
             ("llmp-status-race-" + std::to_string(::getpid()) + "-" +
              std::to_string(counter++) + ".log"))
                .string();
    const int fd = ::open(path_.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    saved_ = ::dup(2);
    if (::dup2(fd, 2) < 0) {
      ::close(saved_);
      saved_ = -1;
    }
    ::close(fd);
  }
  ~StderrCapture() {
    if (saved_ >= 0) {
      ::dup2(saved_, 2);
      ::close(saved_);
    }
    std::remove(path_.c_str());
  }
  StderrCapture(const StderrCapture&) = delete;
  StderrCapture& operator=(const StderrCapture&) = delete;
  std::string content() const {
    std::ifstream in(path_, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  }

 private:
  std::string path_;
  int saved_ = -1;
};

inline EvRequestStart start_ev_s(std::string s, std::string b) {
  return EvRequestStart{std::move(s), std::move(b), "chat", true, 10};
}
inline EvRequestDone done_ev_s(std::string s, std::string b) {
  return EvRequestDone{std::move(s), std::move(b), 200, Duration{1},
                       Duration{2},    5,         10.0, false, false, false};
}

// View double with optional blocking first render (wedged-stderr stand-in).
class BlockingView final : public View {
 public:
  explicit BlockingView(Duration first_sleep) : first_{first_sleep} {}
  void render(TimePoint now, StatusModel& m) override {
    const auto s = m.snapshot(now);
    (void)s;
    if (count_.fetch_add(1) == 0 && first_.count() > 0)
      std::this_thread::sleep_for(first_);
  }
  int count() const { return count_.load(); }

 private:
  Duration first_;
  std::atomic<int> count_{0};
};

}  // namespace

// ---------------------------------------------------------------------------
TEST(test_blocking_view_no_stall) {
  StatusModel m;
  std::atomic<bool> stop{false};
  auto blocker = std::make_unique<BlockingView>(Duration{2000});
  BlockingView* bv = blocker.get();
  std::vector<std::unique_ptr<View>> views;
  views.push_back(std::move(blocker));
  ViewThread vt(m, std::move(views), Duration{50}, stop);
  vt.start();
  CHECK_TRUE(llmp::test::wait_until([&] { return bv->count() >= 1; },
                                    llmp::test::latency(1000)));
  // …the view thread is now mid-2 s-block (wedged stderr). Emit must stay fast:
  const auto e0 = util::now();
  for (int i = 0; i < 1000; ++i)
    m.emit(EvRequestProgress{"sess" + std::to_string(i % 16), "b",
                             static_cast<uint64_t>(i)});
  const auto emit_ms =
      std::chrono::duration_cast<Duration>(util::now() - e0).count();
  CHECK_TRUE(emit_ms <= llmp::test::latency(50).count());  // ≤ 50 ms × slack
  stop.store(true);
  vt.join();  // after the block: loop exits, final drain render runs
  CHECK_TRUE(bv->count() >= 2);
}

// Stop must not lose deliveries: the final drain render flushes everything
// emitted before shutdown (T5 joins last so it can log its retirement, §4.4).
TEST(test_drain_on_stop) {
  StatusModel m;
  std::atomic<bool> stop{false};
  StderrCapture cap;
  std::vector<std::unique_ptr<View>> views;
  views.push_back(std::make_unique<JsonlEventView>());
  ViewThread vt(m, std::move(views), Duration{50}, stop);
  vt.start();
  m.emit(EvBackendState{"a", true, ""});
  m.emit(EvBackendState{"b", false, "x"});
  m.emit(EvBackendState{"c", true, ""});
  stop.store(true);
  vt.join();
  const std::string out = cap.content();
  size_t lines = 0;
  for (char ch : out)
    if (ch == '\n') ++lines;
  CHECK_EQ(lines, 3u);  // every event made it into the stream
}

// ---------------------------------------------------------------------------
TEST(test_emit_storm_consistency) {
  StatusModel m;
  constexpr int N = 8, M = 120;  // 960 events < delivery ring (1024)
  std::vector<std::thread> ts;
  for (int t = 0; t < N; ++t) {
    ts.emplace_back([&m, t] {
      for (int i = 0; i < M; ++i) {
        if (i % 3 == 0)
          m.emit(start_ev_s("t" + std::to_string(t) + "s" + std::to_string(i), "bx"));
        else if (i % 3 == 1)
          m.emit(done_ev_s("t" + std::to_string(t) + "s" + std::to_string(i), "bx"));
        else
          m.emit(EvBackendState{"bx", i % 2 == 0, ""});
      }
    });
  }
  for (auto& th : ts) th.join();

  const auto evs = m.events_since(0);
  CHECK_EQ(evs.size(), static_cast<size_t>(N * M));  // nothing lost…
  bool contiguous = true;
  for (size_t i = 1; i < evs.size(); ++i)
    if (evs[i].seq != evs[i - 1].seq + 1) contiguous = false;
  CHECK_TRUE(contiguous);  // …nothing duplicated; seq gapless
  const uint64_t last = evs.empty() ? 0 : evs.back().seq;
  CHECK_TRUE(m.events_since(last).empty());  // cursor semantics exact

  const auto s = m.snapshot(util::now());
  CHECK_TRUE(s.recent.size() <= 256);
  CHECK_TRUE(s.backends.size() >= 1);
  CHECK_TRUE(s.backends[0].active >= 0);  // never negative under storm
}

// ---------------------------------------------------------------------------
TEST(test_fuzz_event_storm) {
  StatusModel m;
  std::atomic<bool> done{false};
  std::atomic<uint64_t> drained{0};
  std::atomic<uint64_t> progress{0};  // emit+drain liveness signal (watchdog)
  constexpr int K = 100000;

  // Progress event counter feeding the hang net (issue #2 rework): the
  // watchdog measures STALLS, not wall-clock. A wall-clock budget on a
  // fixed-work storm is a machine-capacity measurement dressed up as a
  // liveness check — on 2-core shared runners under ASan/TSan and parallel
  // ctest load the 100k-event storm legitimately outlasted any fixed
  // budget (observed: fired ~10 s in at the silent-slack-1 effective
  // 7.5 s). A wedge stops event progress immediately, so a zero-progress
  // window of latency(7500) catches deadlocks as sharply as before while
  // staying silent for slow-but-live hosts; ctest --timeout stays the
  // backstop for the corner case of wedging AFTER done was set.
  std::thread watchdog([&] {
    const int stall_limit =
        static_cast<int>(llmp::test::latency(7500).count()) / 50;
    uint64_t last = progress.load();
    int stalled = 0;
    while (!done.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      const uint64_t seen = progress.load();
      if (seen != last) {
        last = seen;
        stalled = 0;
      } else if (++stalled >= stall_limit) {
        std::fprintf(stderr, "FUZZ WATCHDOG FIRED\n");
        ::_exit(97);
      }
    }
  });

  std::thread feeder([&] {
    std::mt19937 rng(0xC0FFEE);
    for (int i = 0; i < K; ++i) {
      const std::string sess = (i % 7 == 0) ? "" : "f" + std::to_string(i % 500);
      const std::string be = (i % 11 == 0) ? "" : "fb" + std::to_string(i % 6);
      switch (rng() % 9) {
        case 0: m.emit(EvBackendState{be, rng() % 2 == 0, "detail " + std::to_string(i)}); break;
        case 1: m.emit(start_ev_s(sess, be)); break;
        case 2: m.emit(EvRequestProgress{sess, be, rng()}); break;
        case 3: m.emit(done_ev_s(sess, be)); break;
        case 4: m.emit(EvQueue{be, static_cast<int>(rng() % 100)}); break;
        case 5: m.emit(EvQueueTimeout{sess, be, Duration{static_cast<Duration::rep>(rng() % 100000)}}); break;
        case 6: m.emit(EvAlert{"probe_iteration_overrun",
                               static_cast<util::LogLevel>(rng() % 5), std::string(4096, 'x')}); break;
        case 7: m.emit(EvSessionBound{sess, be, "spill"}); break;
        default: m.emit(EvSessionEvicted{sess, be, "backend_down"}); break;
      }
      progress.fetch_add(1, std::memory_order_relaxed);
    }
  });
  std::thread peeker([&] {
    while (!done.load()) {
      const auto s = m.snapshot(util::now());
      if (s.recent.size() > 256 || s.live.size() > 128 || s.bindings.size() > 64) {
        std::fprintf(stderr, "STATE BOUND VIOLATED: %zu %zu %zu\n", s.recent.size(),
                     s.live.size(), s.bindings.size());
        ::_exit(98);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  std::thread drainer([&] {
    uint64_t cur = 0;
    while (!done.load()) {
      auto evs = m.events_since(cur);
      if (!evs.empty()) {
        cur = evs.back().seq;
        drained.fetch_add(evs.size());
        progress.fetch_add(evs.size(), std::memory_order_relaxed);
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
  });

  feeder.join();
  done.store(true);
  peeker.join();
  drainer.join();
  watchdog.join();

  const auto s = m.snapshot(util::now());
  CHECK_TRUE(s.recent.size() <= 256);   // ring bounds held…
  CHECK_TRUE(s.live.size() <= 128);     // live map cap…
  CHECK_TRUE(s.bindings.size() <= 64);  // display cap…
  CHECK_TRUE(s.bindings_total >= 0);
  CHECK_TRUE(s.backends.size() <= 7);   // fb0..fb5 + "" materialized
  CHECK_TRUE(drained.load() > 0);       // delivery path stayed alive
}

TEST_MAIN()

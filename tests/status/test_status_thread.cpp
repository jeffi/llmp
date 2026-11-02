// status module — thread-safety suite (name matches the CMake `concurrency`
// label → runs under scripts/ci.sh --tsan, 10 s ctest watchdog per test;
// the heavier stress cases live in test_status_race.cpp, also labeled).
//
// Covers (status.md §5 / llmp-spec §4.4 Verification):
//  - test_view_thread: start/tick/stop join clean; render interval ± slack.
//  - test_snapshot_vs_emit_deadlock: two threads hammering emit() (all event
//    types, while holding a foreign mock-L3 lock — the legal L3→L4 shape)
//    and snapshot() (whose gauge pull grabs that same foreign lock BEFORE
//    L4). If L4 were ever held across a gauge callback, these orders
//    interleave into AB-BA and the in-process watchdog fires at 8 s — below
//    ctest's 10 s kill, so the failure is loud. Iteration counts are sized
//    for the pinned 10 s TSan watchdog (spec §4.4); lock-ordering
//    interleavings exercised: 30k+, each snapshot performing a foreign-lock
//    gauge acquisition racing 25k emits.
// All real-time bounds go through test::latency slack (00-infra §4).
#include <llmp/test/test.hpp>

#include <llmp/status/events.hpp>
#include <llmp/status/model.hpp>
#include <llmp/status/viewthread.hpp>
#include <llmp/util/time.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace llmp;
using namespace llmp::status;
using llmp::util::Duration;
using llmp::util::TimePoint;

namespace {

// View double: counts renders, records the injected `now`, snapshots under
// each render (exercises L4 from the view thread).
class CountingView final : public View {
 public:
  void render(TimePoint now, StatusModel& m) override {
    const auto s = m.snapshot(now);
    (void)s;
    ++count_;
    std::lock_guard<std::mutex> g(mtx_);
    times_.push_back(now);
  }
  int count() const { return count_.load(); }
  std::vector<TimePoint> times() {
    std::lock_guard<std::mutex> g(mtx_);
    return times_;
  }

 private:
  std::atomic<int> count_{0};
  std::mutex mtx_;
  std::vector<TimePoint> times_;
};

inline EvRequestStart start_ev_s(std::string s, std::string b) {
  return EvRequestStart{std::move(s), std::move(b), "chat", true, 10};
}
inline EvRequestDone done_ev_s(std::string s, std::string b) {
  return EvRequestDone{std::move(s), std::move(b), 200, Duration{1},
                       Duration{2},    5,         10.0, false, false, false};
}

}  // namespace

// ---------------------------------------------------------------------------
TEST(test_view_thread) {
  StatusModel m;
  std::atomic<bool> stop{false};
  auto counter_v = std::make_unique<CountingView>();
  CountingView* cv = counter_v.get();
  std::vector<std::unique_ptr<View>> views;
  views.push_back(std::move(counter_v));
  const Duration tick{50};
  ViewThread vt(m, std::move(views), tick, stop);
  vt.start();

  // Render cadence: repeated renders, spaced ≈ tick (upper bound with slack).
  const bool got_some =
      llmp::test::wait_until([&] { return cv->count() >= 3; }, llmp::test::latency(2000));
  CHECK_TRUE(got_some);
  const auto ts = cv->times();
  CHECK_TRUE(ts.size() >= 3);
  for (size_t i = 1; i < ts.size(); ++i) {
    const auto gap = std::chrono::duration_cast<Duration>(ts[i] - ts[i - 1]);
    CHECK_TRUE(gap <= tick + llmp::test::latency(100));  // interval ± slack
  }

  // Clean join via the stop flag: bounded by the 250 ms wake-slice (§4.4).
  stop.store(true);
  const auto j0 = util::now();
  vt.join();
  const auto jms = std::chrono::duration_cast<Duration>(util::now() - j0).count();
  CHECK_TRUE(jms <= llmp::test::latency(500).count());
  const int final_count = cv->count();
  vt.join();  // idempotent
  CHECK_EQ(cv->count(), final_count);
}

// ---------------------------------------------------------------------------
TEST(test_snapshot_vs_emit_deadlock) {
  StatusModel m;
  std::mutex foreign;  // stand-in for core's L3 / server's L1 (C18 gauges)
  std::atomic<int> gauge_hits{0};
  m.set_pull_gauges([&foreign, &gauge_hits](StatusModel::Snapshot& s) {
    std::lock_guard<std::mutex> g(foreign);  // legal only because snapshot()
    gauge_hits.fetch_add(1);                 // runs gauges BEFORE acquiring L4
    s.clients_active = 1;
  });

  std::atomic<bool> done{false};
  std::thread watchdog([&] {
    for (int i = 0; i < 150 && !done.load(); ++i)  // 7.5 s in-process watchdog
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (!done.load()) {
      std::fprintf(stderr, "DEADLOCK WATCHDOG FIRED (snapshot/emit)\n");
      std::fflush(stderr);
      ::_exit(97);  // loud fail below ctest's 10 s kill
    }
  });

  auto body = [&](int id) {
    for (int i = 0; i < 25000; ++i) {
      std::lock_guard<std::mutex> g(foreign);  // emit under "L3" (C9 order)
      switch ((i + id) % 9) {
        case 0: m.emit(EvBackendState{"b" + std::to_string(id % 3), i % 2 == 0, "e"}); break;
        case 1: m.emit(start_ev_s("s" + std::to_string(i % 64), "b0")); break;
        case 2: m.emit(EvRequestProgress{"s" + std::to_string(i % 64), "b0",
                                         static_cast<uint64_t>(i)}); break;
        case 3: m.emit(done_ev_s("s" + std::to_string(i % 64), "b0")); break;
        case 4: m.emit(EvQueue{"", i % 5}); break;
        case 5: m.emit(EvQueueTimeout{"sx", "", Duration{10}}); break;
        case 6: m.emit(EvAlert{"evict_queue_overflow", util::LogLevel::Warn, "d"}); break;
        case 7: m.emit(EvSessionBound{"s" + std::to_string(i % 64), "b1", "load"}); break;
        default: m.emit(EvSessionEvicted{"s" + std::to_string(i % 64), "b1", "lru"}); break;
      }
    }
  };
  std::thread t1(body, 0);           // 25k emits — all event types, foreign-held
  std::thread t2([&] {               // 5k snapshots — gauge grabs foreign each;
    for (int i = 0; i < 5000; ++i) {  // 30k+ interleavings vs the emit order
      const auto s = m.snapshot(util::now());
      (void)s;
    }
  });
  t1.join();
  t2.join();
  done.store(true);
  watchdog.join();
  CHECK_TRUE(gauge_hits.load() >= 5000);  // every pull ran the foreign leg
  const auto s = m.snapshot(util::now());
  CHECK_TRUE(s.recent.size() <= 256);     // state stayed bounded & sane
}

TEST_MAIN()

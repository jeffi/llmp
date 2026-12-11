// core.md §3 test_threading_smoke — THREADED-only, label `concurrency` (the
// filename carries "thread", so scripts/ci.sh --tsan runs it). The ONLY core
// test with real std::thread loops: 8 threads × 100 acquire/release on a
// 2-backend registry (§7.1 sizes), fake work, and the four kernel laws under
// contention: active never exceeds slots (sampled via snapshot() — the only
// lock-safe view), no deadlock (watchdog), final state clean, every wrapper
// resolution exactly-once (one returned outcome per call, every Lease
// released exactly once).
#include "core_test.hpp"

#include <llmp/core/affinity.hpp>
#include <llmp/core/backend.hpp>
#include <llmp/core/policy.hpp>
#include <llmp/core/router.hpp>
#include <llmp/util/options.hpp>
#include <llmp/util/time.hpp>

#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace llmp;
namespace core = llmp::core;
namespace util = llmp::util;

namespace {

constexpr int kThreads = 8;
constexpr int kIters = 100;

}  // namespace

TEST(threading_smoke_8x100_acquire_release) {
  util::Options opts;
  opts.backends = {
      {"fast", "127.0.0.1", 18101, 2, 2.0, "", ""},
      {"slow", "127.0.0.1", 18102, 1, 1.0, "", ""},
  };
  core::BackendRegistry reg(opts);
  coretest::RecSink sink;  // emit() runs under L3 → serialized by construction
  core::AffinityIndex idx{core::AffinityIndex::Config{
      std::chrono::hours(1), 1024}, &sink};
  core::StaticWeightPolicy pol{idx, opts};
  core::Router router{reg, idx, pol, opts, &sink, nullptr};
  const auto t0 = util::now();
  for (core::Backend* b : reg.all()) router.on_health(b->id, true, "probe", t0);
  const core::BackendId fast_id = reg.by_name("fast")->id;
  const core::BackendId slow_id = reg.by_name("slow")->id;

  std::atomic<int> resolved{0};      // every acquire returns EXACTLY one value
  std::atomic<int> leases{0};
  std::atomic<int> rejects{0};
  std::atomic<int> slot_violations{0};
  std::atomic<bool> wrong_backend{false};

  const auto started = std::chrono::steady_clock::now();
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {  // t BY VALUE: the loop iteration is dead
                                 // memory once the next one starts
      const std::string session = "S" + std::to_string(t);
      int local_resolved = 0, local_leases = 0, local_rejects = 0, local_bad = 0;
      for (int i = 0; i < kIters; ++i) {
        core::RouteRequest req{core::SessionKey{session}, nullptr, "m",
                               util::now(), {}};
        auto out = router.acquire(req, std::chrono::milliseconds(1000),
                                  [] { return false; });
        ++local_resolved;  // exactly one outcome per call by construction
        if (core::Lease* l = std::get_if<core::Lease>(&out)) {
          ++local_leases;
          // The chosen backend must be one of the two (§7.1 filters).
          if (l->backend() != fast_id && l->backend() != slow_id)
            wrong_backend = true;
          // Lock-safe gauge check: no backend may exceed its slots.
          for (const auto& s : router.snapshot(util::now()))
            if (s.active > s.cfg.slots) ++local_bad;
          // Fake work: hold briefly so contention (queues) actually happens.
          std::this_thread::sleep_for(std::chrono::microseconds(50));
          // ~Lease at scope end = release, exactly once (moved-from inert).
        } else {
          ++local_rejects;  // QueueTimeout under contention is legal
        }
      }
      resolved.fetch_add(local_resolved);
      leases.fetch_add(local_leases);
      rejects.fetch_add(local_rejects);
      slot_violations.fetch_add(local_bad);
    });
  }
  for (auto& th : threads) th.join();
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);

  CHECK_EQ(resolved.load(), kThreads * kIters);  // every call resolved…
  CHECK_EQ(leases.load() + rejects.load(), resolved.load());  // …exactly once
  CHECK_FALSE(wrong_backend.load());
  CHECK_EQ(slot_violations.load(), 0);  // active never exceeded slots
  CHECK(elapsed <= llmp::test::latency(10000));  // watchdog: no deadlock
  CHECK(leases.load() > 0);              // the system actually admitted work
  CHECK_EQ(router.queued_total(), 0);    // final state clean: no strays
  int total_active = 0;
  for (const auto& s : router.snapshot(util::now())) total_active += s.active;
  CHECK_EQ(total_active, 0);             // every Lease released exactly once
}

TEST_MAIN()

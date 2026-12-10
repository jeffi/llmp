// llamacpp module suite IV — the KV cache under concurrent readers
// (concurrency-labelled: this is the TSan case for slots.hpp's "one LEAF mutex,
// poller writes, any reader copies out" claim).
//
// The claim worth testing is not "a mutex exists" but the SHAPE of the
// exchange: the /stats reader must never observe a half-written entry (a state
// that says Ok with the previous backend's rows, or rows being reallocated while
// it formats them), because the same Snapshot is rendered while the health
// poller is mid-write on another thread. TSan sees the data side; the row-count
// assertions see the torn-read side, which a lock can also get wrong (e.g. a
// swap-then-clear written under one lock and read under another).
//
// The v0.4 scoreboard cache (L12) is the same exchange with a WIDER payload —
// 21 numbers and a string behind one copy-out — so it gets its own case below
// rather than riding on this file's name.
#include <llmp/test/test.hpp>

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "llamacpp_test.hpp"

namespace {

using namespace lltest;
using llmp::llamacpp::Adapter;
using llmp::llamacpp::HealthPoller;
using llmp::llamacpp::MetricsCache;
using llmp::llamacpp::SlotInfo;
using llmp::llamacpp::SlotsCache;

std::string slots_payload(int n) {
  std::string s = "[";
  for (int i = 0; i < n; ++i) {
    if (i) s += ",";
    s += "{\"id\":" + std::to_string(i) + ",\"state\":\"" +
         (i % 2 ? "idle" : "processing") + "\",\"n_ctx\":4096,\"n_prompt\":" +
         std::to_string(40 * i) + ",\"n_cache\":" + std::to_string(60 * i) +
         ",\"n_predict\":8,\"cache_prompt\":true}";
  }
  return s + "]";
}

}  // namespace

// ------------------------------------------------------ test_kv_reader_vs_writer

TEST(test_kv_reader_vs_writer) {
  // Vary the row count so a torn read cannot hide behind a constant shape: the
  // reader sees either a complete N-row entry or a complete M-row one, never a
  // vector being grown underneath it.
  CannedServer srv([&](const std::string&, const std::string& path) -> CannedServer::Resp {
    static std::atomic<int> n{2};
    if (path == "/health") return {200, "{\"status\":\"ok\"}"};
    if (path == "/v1/models") return {200, "{\"data\":[]}"};
    if (path == "/slots") {
      const int rows = 2 + (n.fetch_add(1) % 6);
      return {200, slots_payload(rows)};
    }
    return {404, "{}"};
  });
  REQUIRE(srv.started());

  PollerEnv env({srv.port()});
  env.opts.health_interval = std::chrono::seconds(10);  // one probe; then healthy
  env.opts.ui_slots = true;
  env.opts.ui_slots_interval = std::chrono::milliseconds(1);
  SlotsCache cache;
  env.poller = std::make_unique<HealthPoller>(env.ptrs, *env.router, env.models, env.opts);
  env.poller->set_slots_cache(&cache);

  std::atomic<bool> done{false};
  std::atomic<int> ok_reads{0}, pending_reads{0}, bad_reads{0};

  std::thread reader([&] {
    while (!done.load()) {
      const SlotsCache::Entry e = cache.get("b1");
      switch (e.state) {
        case SlotsCache::State::Ok:
          // An Ok entry is only ever a completed read: rows present AND dated.
          if (!e.rows.empty() && e.at != util::TimePoint{}) ++ok_reads;
          else ++bad_reads;
          for (const auto& r : e.rows) (void)r.n_cache;  // touch the copy
          break;
        case SlotsCache::State::Pending:
        case SlotsCache::State::Unavailable:
        case SlotsCache::State::Unsupported:
          ++pending_reads;
          break;
        case SlotsCache::State::Off:
          ++bad_reads;  // never set by a poller
          break;
      }
    }
  });

  const TimePoint start = t_at(1);  // nonzero: `at` stays meaningful
  for (int i = 0; i < 600; ++i) {
    env.poller->tick(start + std::chrono::milliseconds(i));
    // A second backend name read from the writing thread too, so put() and
    // get() of DIFFERENT keys race (the map's own structure, not one entry).
    cache.put("other", SlotsCache::Entry{});
    (void)cache.get("missing");
  }
  done.store(true);
  reader.join();

  CHECK_EQ(bad_reads.load(), 0);
  CHECK_TRUE(ok_reads.load() > 0);
  CHECK_TRUE(pending_reads.load() >= 0);  // reads that landed before the first poll
  CHECK(cache.get("b1").state == SlotsCache::State::Ok);
}

// --------------------------------------------- test_latch_two_writer_threads --
//
// The 501 latch has two owners in the app, on different threads: the KV panel
// reads and writes it on the health poller (T4), erase-on-evict reads and writes
// it on the maintenance ticker (T3). v0.3 created the second writer — the flag
// predates the panel and was a plain bool while only T3 touched it, which was
// correct then and is a race now. TSan is the check for the memory side; the
// request counter is the functional half: once either thread has seen the 501,
// neither may spend another /slots. The erase path is deliberately called past
// its own 1 s debounce on every iteration, so a latch that is NOT shared (a
// per-thread copy, or a value cached in a register) costs one request per
// iteration instead of one, ever.
//
// The assertions pass EITHER WAY, and that is the whole point: the unordered read
// returns the bit that was already wanted. This case exists for the TSan report,
// which gates nothing unless the test ENVIRONMENT sets
// TSAN_OPTIONS=halt_on_error=1 (llmp-spec §4.4 "Verification") — verified by
// reverting the flag to a plain bool: the report appears and, with that option,
// `ctest` fails the test instead of printing it and passing.
TEST(test_latch_two_writer_threads) {
  CannedServer srv([](const std::string&, const std::string& path) -> CannedServer::Resp {
    if (path == "/health") return {200, "{\"status\":\"ok\"}"};
    if (path == "/v1/models") return {200, "{\"object\":\"list\",\"data\":[]}"};
    if (path == "/slots") return {501, "{\"error\":\"slot reporting disabled\"}"};
    return {404, "{}"};
  });
  REQUIRE(srv.started());

  PollerEnv env({srv.port()});
  REQUIRE_MSG(env.ptrs.size() == 1U, "one backend, one adapter");
  Adapter* a = env.ptrs[0];

  std::atomic<int> kv_unsupported{0};
  std::atomic<int> erase_calls{0};
  std::thread kv([&] {
    for (int i = 0; i < 3000; ++i) {
      std::vector<SlotInfo> rows;
      std::string err;
      if (a->read_slots(rows, err) == Adapter::SlotsRead::Unsupported) ++kv_unsupported;
    }
  });
  std::thread erase([&] {
    for (int i = 0; i < 3000; ++i) {
      std::string err;
      a->erase_idle_slots(err, t_at(2000LL * i));  // 2 s apart: never debounced
      ++erase_calls;
    }
  });
  kv.join();
  erase.join();

  // At most one request EACH: both may read the flag as false before the other's
  // write exists. Two is the honest ceiling, not one.
  const size_t during = srv.count("GET /slots");
  CHECK_TRUE(during <= 2U);
  CHECK_TRUE(kv_unsupported.load() > 0);
  CHECK_EQ(erase_calls.load(), 3000);

  // Latched is latched: another 2000 rounds on both paths spend nothing.
  for (int i = 0; i < 2000; ++i) {
    std::vector<SlotInfo> rows;
    std::string err;
    (void)a->read_slots(rows, err);
    (void)a->erase_idle_slots(err, t_at(2000LL * i));
  }
  CHECK_EQ(srv.count("GET /slots"), during);
}

// ------------------------------------------- test_metrics_reader_vs_writer --
//
// L12 is L10's shape with a wider payload: the /stats gauge pull copies out 21
// numbers and a string while the poller writes the same key every
// --ui-backend-metrics-interval. The payload is built so every response is
// INTERNALLY COHERENT (prompt_tokens is exactly 10x requests, reused 9x, and an
// idle answer carries no tok_s at all — the vendor's own null), so a reader
// that ever saw two writes interleaved would catch it as an arithmetic
// mismatch, not as a shrug. TSan gates the memory side; these assertions gate
// the "a copy-out is one instant" side.
TEST(test_metrics_reader_vs_writer) {
  CannedServer srv([&](const std::string&, const std::string& path) -> CannedServer::Resp {
    static std::atomic<int> k{0};
    if (path == "/health") return {200, "{\"status\":\"ok\"}"};
    if (path == "/v1/models") return {200, "{\"data\":[]}"};
    if (path == "/metrics") {
      const int n = k.fetch_add(1) + 1;
      const bool gen = n % 2 == 0;  // half the answers are the idle shape
      return {200,
              "{\"live\":{\"state\":\"" + std::string(gen ? "generating" : "idle") +
              "\",\"queued\":" + std::to_string(n) + ",\"running\":1,"
              "\"tok_s\":" + (gen ? std::string("40.0") : std::string("null")) +
              "},\"totals\":{\"requests\":" + std::to_string(n) +
              ",\"prompt_tokens\":" + std::to_string(10 * n) +
              ",\"reused\":" + std::to_string(9 * n) + "}}"};
    }
    return {404, "{}"};
  });
  REQUIRE(srv.started());

  PollerEnv env({srv.port()});
  env.opts.health_interval = std::chrono::seconds(10);  // one probe; then healthy
  env.opts.ui_backend_metrics = true;
  env.opts.ui_backend_metrics_interval = std::chrono::milliseconds(1);
  MetricsCache cache;
  env.poller = std::make_unique<HealthPoller>(env.ptrs, *env.router, env.models, env.opts);
  env.poller->set_metrics_cache(&cache);

  std::atomic<bool> done{false};
  std::atomic<int> ok_reads{0}, torn_reads{0};
  std::thread reader([&] {
    while (!done.load()) {
      const MetricsCache::Entry e = cache.get("b1");
      if (e.state != MetricsCache::State::Ok) continue;
      // Every completed read is ONE instant of the vendor's document.
      if (e.metrics.prompt_tokens != 10 * e.metrics.requests ||
          e.metrics.reused != 9 * e.metrics.requests ||
          (e.metrics.live_state == "idle" && e.metrics.live_tok_s >= 0) ||
          (e.metrics.live_state == "generating" && e.metrics.live_tok_s < 0) ||
          e.at == util::TimePoint{}) {
        ++torn_reads;
      } else {
        ++ok_reads;
      }
    }
  });

  const TimePoint start = t_at(1);  // nonzero: `at` stays meaningful
  for (int i = 0; i < 600; ++i) {
    env.poller->tick(start + std::chrono::milliseconds(i));
    cache.put("other", MetricsCache::Entry{});  // the MAP races, not one entry
    (void)cache.get("missing");
  }
  done.store(true);
  reader.join();

  CHECK_EQ(torn_reads.load(), 0);
  CHECK_TRUE(ok_reads.load() > 0);
  CHECK(cache.get("b1").state == MetricsCache::State::Ok);
}

TEST_MAIN()

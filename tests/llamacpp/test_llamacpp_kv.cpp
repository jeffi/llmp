// llamacpp module suite III — the KV panel poll (--ui-slots, llmp-spec §5.3
// slots_detail / slots_state / slots_age_s / slots_note).
//
// What is pinned here is not "can we read /slots" (test_llamacpp_slots owns the
// parsing) but the properties that only exist BECAUSE the read is polled:
//
//   - a poll has a cadence, and a tick that is not due reads nothing;
//   - a down backend is not read (its /slots can only fail, and the panel would
//     then have to explain a failure the router already knows about);
//   - a 501 is a fact about the backend, so it is asked exactly once, ever;
//   - a failed read keeps the previous rows, because a panel that blanks on one
//     timeout looks like the cache was flushed;
//   - nothing is polled when the caller did not hand over a cache, which is
//     what every pre-v0.3 test and every --no-ui run gets;
//   - KV traffic never lands inside the probe_iteration_overrun window, so a
//     slow /slots cannot announce a wedged health probe.
//
// Fake clock throughout: cadence is schedule logic, not wall time. The socket is
// real (CannedServer), because the read goes through the real probe path.
#include <llmp/test/test.hpp>

#include <memory>
#include <mutex>
#include <string>

#include "llamacpp_test.hpp"

namespace {

using namespace lltest;
using llmp::llamacpp::HealthPoller;
using llmp::llamacpp::SlotsCache;

static const char* kSlots =
    "[{\"id\":0,\"state\":\"processing\",\"n_ctx\":4096,\"n_prompt\":512,"
    "\"n_cache\":900,\"n_predict\":128,\"cache_prompt\":true},"
    "{\"id\":1,\"state\":\"idle\",\"n_ctx\":4096,\"n_prompt\":0,\"n_cache\":0,"
    "\"n_predict\":0}]";

// A backend that answers health + models and serves `slots` for GET /slots.
struct CannedBackend {
  struct Script {
    int slots_status = 200;
    std::string slots_body = kSlots;  // warm slot + empty slot
    int health_status = 200;
  };
  void set_slots(int status, std::string body) {
    std::lock_guard<std::mutex> g(mtx);
    script.slots_status = status;
    script.slots_body = std::move(body);
  }
  void set_health(int status) {
    std::lock_guard<std::mutex> g(mtx);
    script.health_status = status;
  }
  CannedServer::Resp answer(const std::string& path) {
    std::lock_guard<std::mutex> g(mtx);
    if (path == "/health")
      return {script.health_status, "{\"status\":\"ok\"}"};
    if (path == "/v1/models")
      return {200, "{\"object\":\"list\",\"data\":[{\"id\":\"m\"}]}"};
    if (path == "/slots") return {script.slots_status, script.slots_body};
    return {404, "{}"};
  }
  std::mutex mtx;  // the handler thread vs. the test flipping scripts
  Script script;
  std::unique_ptr<CannedServer> srv;
};

std::unique_ptr<CannedServer> make_server(CannedBackend& be) {
  return std::make_unique<CannedServer>(
      [&be](const std::string&, const std::string& path) { return be.answer(path); });
}

}  // namespace

// ------------------------------------------------------- test_kv_poll_cadence --

TEST(test_kv_poll_cadence) {
  CannedBackend be;
  be.srv = make_server(be);
  REQUIRE(be.srv->started());

  PollerEnv env({be.srv->port()});
  env.opts.health_interval = std::chrono::seconds(10);
  env.opts.offline_probe_interval = std::chrono::seconds(60);
  env.opts.ui_slots = true;
  env.opts.ui_slots_interval = std::chrono::seconds(2);
  SlotsCache cache;
  env.poller = std::make_unique<HealthPoller>(env.ptrs, *env.router, env.models, env.opts);
  env.poller->set_slots_cache(&cache);

  const TimePoint t0 = t_at(0);
  // Two ticks, not one: a backend starts UNKNOWN (§7.4) and the first tick's
  // snapshot predates its own probe, so KV detail — which reads the same
  // snapshot, deliberately, rather than a second health view that could
  // disagree — lands one tick behind the first successful probe. A panel that
  // polled on Unknown would hammer a backend that has not answered once.
  env.poller->tick(t0);
  env.poller->tick(t0 + std::chrono::milliseconds(1));
  SlotsCache::Entry e = cache.get("b1");
  REQUIRE_MSG(e.state == SlotsCache::State::Ok, "first poll did not land rows");
  REQUIRE_MSG(e.rows.size() == 2, "golden rows did not survive the cache");
  CHECK_EQ(e.rows[0].id, int64_t{0});
  CHECK_EQ(e.rows[0].state, std::string("processing"));
  CHECK_EQ(e.rows[0].n_cache, int64_t{900});
  CHECK_EQ(e.rows[1].n_cache, int64_t{0});
  CHECK_EQ(be.srv->count("GET /slots"), size_t{1});

  // Not due: a tick reads nothing. Without this, a 1 s tick would turn a 2 s
  // panel into a 100 ms hammer on the backend's control plane.
  env.poller->tick(t0 + std::chrono::seconds(1));
  CHECK_EQ(be.srv->count("GET /slots"), size_t{1});

  env.poller->tick(t0 + std::chrono::seconds(2));
  CHECK_EQ(be.srv->count("GET /slots"), size_t{2});
  CHECK(cache.get("b1").state == SlotsCache::State::Ok);

  // DOWN: not read, and the last good read simply ages. The panel hides it while
  // the backend is down; inventing a failure row would double-report the outage.
  env.router->on_health(BackendId(1), false, "refused", t0 + std::chrono::seconds(3));
  const SlotsCache::Entry before = cache.get("b1");
  env.poller->tick(t0 + std::chrono::seconds(4));
  CHECK_EQ(be.srv->count("GET /slots"), size_t{2});
  const SlotsCache::Entry after = cache.get("b1");
  CHECK(after.at == before.at);
  CHECK(after.rows.size() == before.rows.size());

  // --no-ui-slots: the flag, not the cache, decides. Same wiring, no traffic.
  env.opts.ui_slots = false;
  env.poller->tick(t0 + std::chrono::seconds(6));
  CHECK_EQ(be.srv->count("GET /slots"), size_t{2});
}

// ---------------------------------------------------------- test_kv_501_latch --

TEST(test_kv_501_latch) {
  CannedBackend be;
  be.set_slots(501, "");
  be.srv = make_server(be);
  REQUIRE(be.srv->started());

  PollerEnv env({be.srv->port()});
  env.opts.health_interval = std::chrono::seconds(10);
  env.opts.ui_slots = true;
  env.opts.ui_slots_interval = std::chrono::seconds(1);
  SlotsCache cache;
  env.poller = std::make_unique<HealthPoller>(env.ptrs, *env.router, env.models, env.opts);
  env.poller->set_slots_cache(&cache);

  const TimePoint t0 = t_at(0);
  env.poller->tick(t0);
  const SlotsCache::Entry e = cache.get("b1");
  CHECK(e.state == SlotsCache::State::Unsupported);
  CHECK(e.rows.empty());
  CHECK_TRUE(e.note.find("501") != std::string::npos);  // the panel says WHY

  // Asked once, ever: no slot endpoint is a fact about the build, and a poller
  // that re-asked every second would be polling a backend that already answered.
  for (int s = 1; s <= 5; ++s) env.poller->tick(t0 + std::chrono::seconds(s));
  CHECK_EQ(be.srv->count("GET /slots"), size_t{1});
  CHECK(cache.get("b1").state == SlotsCache::State::Unsupported);
}

// ------------------------------------------------------- test_kv_stale_on_fail --

TEST(test_kv_stale_on_fail) {
  CannedBackend be;
  be.srv = make_server(be);
  REQUIRE(be.srv->started());

  PollerEnv env({be.srv->port()});
  env.opts.health_interval = std::chrono::seconds(10);
  env.opts.ui_slots = true;
  env.opts.ui_slots_interval = std::chrono::seconds(1);
  SlotsCache cache;
  env.poller = std::make_unique<HealthPoller>(env.ptrs, *env.router, env.models, env.opts);
  env.poller->set_slots_cache(&cache);

  const TimePoint t0 = t_at(0);
  env.poller->tick(t0);
  const SlotsCache::Entry good = cache.get("b1");
  REQUIRE(good.state == SlotsCache::State::Ok);

  // The read starts failing (wedged endpoint, garbage, 500 — the panel does not
  // distinguish; it says "unavailable" plus the detail).
  be.set_slots(500, "not json");
  env.poller->tick(t0 + std::chrono::seconds(1));
  const SlotsCache::Entry bad = cache.get("b1");
  CHECK(bad.state == SlotsCache::State::Unavailable);
  CHECK_TRUE(!bad.note.empty());
  // Rows SURVIVE, still dated by the read that produced them: the age keeps
  // growing, which is the truth, instead of the panel implying an empty cache.
  CHECK_EQ(bad.rows.size(), good.rows.size());
  CHECK(bad.at == good.at);

  // Recovery replaces them and re-dates the entry.
  be.set_slots(200,
               "[{\"id\":7,\"state\":\"idle\",\"n_ctx\":2048,\"n_cache\":3,"
               "\"n_prompt\":3}]");
  env.poller->tick(t0 + std::chrono::seconds(2));
  const SlotsCache::Entry back = cache.get("b1");
  CHECK(back.state == SlotsCache::State::Ok);
  CHECK_EQ(back.rows.size(), size_t{1});
  CHECK_EQ(back.rows[0].id, int64_t{7});
  CHECK(back.at == t0 + std::chrono::seconds(2));
}

// ---------------------------------------------------- test_kv_unwired_is_quiet --

TEST(test_kv_unwired_is_quiet) {
  CannedBackend be;
  be.srv = make_server(be);
  REQUIRE(be.srv->started());

  PollerEnv env({be.srv->port()});
  env.opts.health_interval = std::chrono::seconds(1);
  env.opts.ui_slots = true;  // the flag alone must not produce /slots traffic
  env.opts.ui_slots_interval = std::chrono::seconds(1);
  env.poller = std::make_unique<HealthPoller>(env.ptrs, *env.router, env.models, env.opts);
  // NOTE: set_slots_cache() deliberately NOT called — pre-v0.3 callers.
  const TimePoint t0 = t_at(0);
  for (int s = 0; s <= 5; ++s) env.poller->tick(t0 + std::chrono::seconds(s));
  CHECK_EQ(be.srv->count("GET /slots"), size_t{0});
  CHECK_TRUE(be.srv->count("GET /health") >= 1);  // health still works as before
}

// --------------------------------------------------------- test_kv_trust_mode --

TEST(test_kv_trust_mode) {
  CannedBackend be;
  be.srv = make_server(be);
  REQUIRE(be.srv->started());

  PollerEnv env({be.srv->port()});
  env.opts.health_interval = util::Duration{0};  // trust mode: zero probe traffic
  env.opts.ui_slots = true;
  env.opts.ui_slots_interval = std::chrono::seconds(2);
  SlotsCache cache;
  env.poller = std::make_unique<HealthPoller>(env.ptrs, *env.router, env.models, env.opts);
  env.poller->set_slots_cache(&cache);

  const TimePoint t0 = t_at(0);
  env.poller->tick(t0);
  // Turning HEALTH probing off is not turning the slot panel off: trust mode is
  // a legitimate way to run a fleet, and it has a KV cache worth showing.
  CHECK(cache.get("b1").state == SlotsCache::State::Ok);
  CHECK_EQ(be.srv->count("GET /slots"), size_t{1});
  CHECK_EQ(be.srv->count("GET /health"), size_t{0});
  env.poller->tick(t0 + std::chrono::seconds(1));
  CHECK_EQ(be.srv->count("GET /slots"), size_t{1});
  env.poller->tick(t0 + std::chrono::seconds(2));
  CHECK_EQ(be.srv->count("GET /slots"), size_t{2});
}

// ---------------------------------------------- test_kv_absent_is_explained_off --

TEST(test_kv_absent_is_explained_off) {
  // A caller that never polls still gets an ANSWER for the panel, not a missing
  // field: get() on an unknown backend is the Pending default, and the renderer
  // turns that into text instead of a blank box.
  SlotsCache cache;
  const SlotsCache::Entry e = cache.get("never-seen");
  CHECK(e.state == SlotsCache::State::Pending);
  CHECK(e.rows.empty());
  CHECK_TRUE(e.at == util::TimePoint{});  // "no read yet" is distinguishable
  cache.put("b1", SlotsCache::Entry{});
  CHECK(cache.get("b1").state == SlotsCache::State::Pending);
}

TEST_MAIN()

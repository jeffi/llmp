// llamacpp module suite I — health, model registry, poller cadence
// (llamacpp.md §4: test_health, test_models, test_health_poller,
// test_dual_cadence). Live behavior against mockllama on loopback; scheduling
// on a FAKE clock except where §3 pins real time. Timing only through
// llmp::test::latency() slack.
#include <llmp/test/test.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "llamacpp_test.hpp"

namespace {

using namespace lltest;
namespace json = llmp::json;
using llmp::llamacpp::Adapter;
using llmp::llamacpp::HealthPoller;
using llmp::llamacpp::ModelRegistry;

// REQUIRES the resolved binary up front: cases spawning mocks need it.
void require_binary() {
  REQUIRE_MSG(!mtest::g_binary.empty(), "mockllama binary not found (set LLMP_MOCKLLAMA)");
}

// health_probe_count from a mock's /control/state (mockllama §2).
int64_t health_count(uint16_t port) {
  auto c = make_client(port);
  return get_json(c, "/control/state").at("health_probe_count").as_int();
}

std::string to_str(uint16_t p) { return std::to_string(p); }

}  // namespace

// ---------------------------------------------------------------- test_health --

TEST(test_health) {
  require_binary();
  MockProc ok_m({"--port", "0"});
  const int fail_port = llmp::test::LoopbackPort();
  REQUIRE_MSG(fail_port > 0, "LoopbackPort failed");
  MockProc flaky_m({"--port", to_str(static_cast<uint16_t>(fail_port)), "--fail-health"});
  REQUIRE(ok_m.started() && ok_m.port() > 0);
  REQUIRE_MSG(flaky_m.started() && flaky_m.port() > 0, "fail-health spawn failed");
  const int dead_port = llmp::test::LoopbackPort();
  REQUIRE(dead_port > 0);

  PollerEnv env({ok_m.port(), flaky_m.port(), static_cast<uint16_t>(dead_port)});
  Adapter* a_ok = env.ptrs[0];
  Adapter* a_503 = env.ptrs[1];
  Adapter* a_dead = env.ptrs[2];
  const TimePoint t0 = t_at(0);

  // ok → healthy (result feeds Router::on_health — the ONLY routing input).
  std::string err;
  CHECK(a_ok->probe_health(t0, err));
  env.router->on_health(1, true, err, t0);
  CHECK(env.healthy(1, t0));

  // 503 loading → unhealthy immediately; err carries the loading detail.
  CHECK_FALSE(a_503->probe_health(t0, err));
  CHECK_CONTAINS(err, "Loading");
  env.router->on_health(2, false, err, t0);
  CHECK_FALSE(env.healthy(2, t0));
  CHECK_CONTAINS(env.last_error(2), "Loading");

  // conn refused → unhealthy with the transport enum in the text.
  CHECK_FALSE(a_dead->probe_health(t0, err));
  CHECK_CONTAINS(err, "ConnectRefused");
  env.router->on_health(3, false, err, t0);
  CHECK_CONTAINS(env.last_error(3), "ConnectRefused");

  // Consecutive-failure counter text (§3 flapping note).
  CHECK_FALSE(a_dead->probe_health(t0, err));
  CHECK_CONTAINS(err, "2 consecutive");
  CHECK_FALSE(a_dead->probe_health(t0, err));
  CHECK_CONTAINS(err, "3 consecutive");

  // Recovery: healthy answer on the same endpoint resets the counter.
  flaky_m.kill_now();
  MockProc recovered({"--port", to_str(static_cast<uint16_t>(fail_port))});
  REQUIRE_MSG(recovered.started() && recovered.port() > 0, "recovery spawn failed");
  CHECK(a_503->probe_health(t0, err));  // counter reset, err cleared
  env.router->on_health(2, true, err, t0);
  CHECK(env.healthy(2, t0));
  recovered.kill_now();
  CHECK_FALSE(a_503->probe_health(t0, err));  // down again: counting restarts…
  CHECK_CONTAINS(err, "1 consecutive");       // …not a continuation of 3.
}

// ----------------------------------------------------------------- test_models --

TEST(test_models) {
  // Union across 3 backends; duplicate ids: first-seen backend wins (§2).
  ModelRegistry reg;
  reg.update(1, {"alpha", "beta"});
  reg.update(2, {"beta", "gamma"});
  reg.update(3, {"gamma", "delta"});
  const json::Value doc = reg.oai_models_document();
  REQUIRE(doc.is_object());
  CHECK_EQ(std::string(doc.at("object").as_string()), std::string("list"));
  REQUIRE_MSG(doc.at("data").is_array(), "data must be an array");
  REQUIRE_MSG(doc.at("data").size() == std::size_t{4}, "union size");
  const char* expect[] = {"alpha", "beta", "gamma", "delta"};
  for (size_t i = 0; i < 4; ++i) {
    const json::Value& e = doc.at("data").at(i);
    CHECK_EQ(std::string(e.at("id").as_string()), std::string(expect[i]));
    CHECK_EQ(std::string(e.at("object").as_string()), std::string("model"));
    CHECK_EQ(std::string(e.at("owned_by").as_string()), std::string("llmp"));
    CHECK(e.at("created").is_int());
    CHECK(e.at("created").as_int() >= 1600000000);  // llmp start epoch (§3)
  }
  const int64_t created = doc.at("data").at(0).at("created").as_int();
  CHECK_EQ(doc.at("data").at(3).at("created").as_int(), created);  // static shape

  // An id leaves the union only when its LAST reporter drops it.
  reg.update(2, {"beta"});  // gamma still reported by backend 3
  CHECK_EQ(reg.oai_models_document().at("data").size(), std::size_t{4});
  reg.update(3, {});  // last reporter of gamma/delta gone
  const json::Value after = reg.oai_models_document();
  REQUIRE(after.at("data").is_array());
  CHECK_EQ(after.at("data").size(), std::size_t{2});
  CHECK_EQ(std::string(after.at("data").at(0).at("id").as_string()), std::string("alpha"));
  CHECK_EQ(std::string(after.at("data").at(1).at("id").as_string()), std::string("beta"));
}

TEST(test_models_refresh_cadence_and_stale) {
  // §3: refresh at startup and every health_interval * 4; a failure keeps
  // the previous document. CannedServer lets us count /v1/models hits, then
  // break ONLY the model endpoint (stale-doc on failure while healthy),
  // then remove the server entirely (backend → Unhealthy).
  std::atomic<bool> models_broken{false};
  auto srv = std::make_unique<CannedServer>([&models_broken](const std::string& method,
                                                             const std::string& path) {
    (void)method;
    if (path == "/health") return CannedServer::Resp{200, "{\"status\":\"ok\"}"};
    if (path == "/v1/models") {
      if (models_broken.load()) return CannedServer::Resp{500, "{\"error\":{\"message\":\"nope\"}}"};
      return CannedServer::Resp{200, "{\"object\":\"list\",\"data\":[{\"id\":\"alpha\"}]}"};
    }
    return CannedServer::Resp{404, "{}"};
  });
  REQUIRE(srv->started());
  PollerEnv env({srv->port()});
  env.opts.health_interval = std::chrono::seconds(10);
  env.poller = std::make_unique<HealthPoller>(env.ptrs, *env.router, env.models, env.opts);

  const TimePoint t0 = t_at(0);
  env.poller->tick(t0);  // startup: health + models
  CHECK(srv->count("GET /health") == std::size_t{1});
  CHECK(srv->count("GET /v1/models") == std::size_t{1});
  CHECK(env.healthy(1, t0));
  CHECK_EQ(std::string(env.models.oai_models_document().at("data").at(0).at("id").as_string()),
           std::string("alpha"));

  for (int i = 1; i <= 3; ++i) {  // plain health ticks: no model refresh
    env.poller->tick(t0 + std::chrono::seconds(10 * i));
    CHECK(srv->count("GET /v1/models") == std::size_t{1});
  }
  env.poller->tick(t0 + std::chrono::seconds(40));  // health_interval * 4
  CHECK(srv->count("GET /v1/models") == std::size_t{2});

  // Refresh FAILURE (backend healthy, /v1/models 500): attempt lands, fails,
  // previous document stands (§3) and routing is untouched.
  models_broken.store(true);
  const TimePoint t_fail = t0 + std::chrono::seconds(80);
  env.poller->tick(t_fail);
  CHECK(srv->count("GET /v1/models") == std::size_t{3});  // it DID attempt
  CHECK(env.healthy(1, t_fail));                          // health unaffected
  CHECK_EQ(std::string(env.models.oai_models_document().at("data").at(0).at("id").as_string()),
           std::string("alpha"));                         // stale doc kept

  // Backend gone entirely → Unhealthy; document still stale-but-present.
  srv.reset();  // kill the scripted backend NOW
  const TimePoint t_dead = t0 + std::chrono::seconds(90);
  env.poller->tick(t_dead);
  CHECK_FALSE(env.healthy(1, t_dead));  // health probe failed too
  const json::Value doc = env.models.oai_models_document();
  CHECK_EQ(doc.at("data").size(), std::size_t{1});  // stale doc SURVIVES
  CHECK_EQ(std::string(doc.at("data").at(0).at("id").as_string()), std::string("alpha"));
}

// ----------------------------------------------------------- test_health_poller --

TEST(test_health_poller) {
  // Tick schedules probes for EXACTLY the healthy-due backends per interval,
  // and no probe storm when 2 backends are down (offline cadence applies).
  require_binary();
  MockProc a({"--port", "0"});
  MockProc b({"--port", "0", "--fail-health"});
  MockProc c({"--port", "0", "--fail-health"});
  REQUIRE(a.started() && a.port() > 0);
  REQUIRE(b.started() && b.port() > 0);
  REQUIRE_MSG(c.started() && c.port() > 0, "third mock spawn failed");

  PollerEnv env({a.port(), b.port(), c.port()});
  env.opts.health_interval = std::chrono::seconds(10);
  env.opts.offline_probe_interval = std::chrono::seconds(60);
  env.poller = std::make_unique<HealthPoller>(env.ptrs, *env.router, env.models, env.opts);

  const TimePoint t0 = t_at(0);
  env.poller->tick(t0);  // startup: all Unknown probed once (§7.4)
  CHECK_EQ(health_count(a.port()), int64_t{1});
  CHECK_EQ(health_count(b.port()), int64_t{1});
  CHECK_EQ(health_count(c.port()), int64_t{1});
  CHECK(env.healthy(1, t0));
  CHECK_FALSE(env.healthy(2, t0));
  CHECK_FALSE(env.healthy(3, t0));

  env.poller->tick(t0 + std::chrono::seconds(5));  // nobody due
  CHECK_EQ(health_count(a.port()), int64_t{1});

  env.poller->tick(t0 + std::chrono::seconds(10));  // only A (healthy) is due
  CHECK_EQ(health_count(a.port()), int64_t{2});
  CHECK_EQ(health_count(b.port()), int64_t{1});

  env.poller->tick(t0 + std::chrono::seconds(20));
  env.poller->tick(t0 + std::chrono::seconds(30));
  env.poller->tick(t0 + std::chrono::seconds(40));
  env.poller->tick(t0 + std::chrono::seconds(50));
  CHECK_EQ(health_count(a.port()), int64_t{6});
  // Down backends sit at the offline cadence — 4 more ticks produced NOTHING
  // (the probe-storm guard).
  CHECK_EQ(health_count(b.port()), int64_t{1});
  CHECK_EQ(health_count(c.port()), int64_t{1});

  env.poller->tick(t0 + std::chrono::seconds(60));  // offline re-probe: exactly one
  CHECK_EQ(health_count(b.port()), int64_t{2});
  CHECK_EQ(health_count(c.port()), int64_t{2});
  CHECK_EQ(health_count(a.port()), int64_t{7});
}

// ----------------------------------------------------------- test_dual_cadence --

TEST(test_dual_cadence) {
  // FAKE clock: cadence transitions exactly (llamacpp §4 bullet list).
  std::atomic<bool> b_up{false};
  CannedServer srv_a([](const std::string&, const std::string& path) {
    return CannedServer::Resp{path == "/health" ? 200 : 404, "{\"status\":\"ok\"}"};
  });
  CannedServer srv_b([&b_up](const std::string&, const std::string& path) {
    if (path != "/health") return CannedServer::Resp{404, "{}"};
    return b_up.load() ? CannedServer::Resp{200, "{\"status\":\"ok\"}"}
                       : CannedServer::Resp{503, "{\"error\":{\"message\":\"Loading model\"}}"};
  });
  REQUIRE(srv_a.started() && srv_b.started());

  PollerEnv env({srv_a.port(), srv_b.port()});
  env.opts.health_interval = std::chrono::seconds(15);
  env.opts.offline_probe_interval = std::chrono::seconds(60);
  env.poller = std::make_unique<HealthPoller>(env.ptrs, *env.router, env.models, env.opts);
  const auto A = [&srv_a] { return srv_a.count("GET /health"); };
  const auto B = [&srv_b] { return srv_b.count("GET /health"); };

  const TimePoint t0 = t_at(0);
  env.poller->tick(t0);  // startup: every Unknown backend probed once
  CHECK_EQ(A(), std::size_t{1});
  CHECK_EQ(B(), std::size_t{1});
  CHECK(env.healthy(1, t0));
  CHECK_FALSE(env.healthy(2, t0));

  env.poller->tick(t0 + std::chrono::seconds(15));  // healthy cadence for A only
  CHECK_EQ(A(), std::size_t{2});
  CHECK_EQ(B(), std::size_t{1});

  env.poller->tick(t0 + std::chrono::seconds(30));
  CHECK_EQ(A(), std::size_t{3});
  CHECK_EQ(B(), std::size_t{1});  // B's next probe is at the OFFLINE interval

  env.poller->tick(t0 + std::chrono::seconds(60));  // B retried once, still down
  CHECK_EQ(B(), std::size_t{2});
  b_up.store(true);  // B heals; it only re-joins at its scheduled probe

  env.poller->tick(t0 + std::chrono::seconds(75));
  env.poller->tick(t0 + std::chrono::seconds(105));
  CHECK_EQ(B(), std::size_t{2});  // down backends stay quiet past the fast cadence

  env.poller->tick(t0 + std::chrono::seconds(120));  // scheduled retry → Healthy
  CHECK_EQ(B(), std::size_t{3});
  CHECK(env.healthy(2, t0 + std::chrono::seconds(120)));

  env.poller->tick(t0 + std::chrono::seconds(135));  // …and back on the FAST cadence
  CHECK_EQ(B(), std::size_t{4});

  // --health-interval 0 → ZERO probes; backends start Healthy (§7.4 trust).
  PollerEnv trust({srv_a.port()});
  trust.opts.health_interval = std::chrono::seconds(0);
  trust.poller = std::make_unique<HealthPoller>(trust.ptrs, *trust.router, trust.models,
                                                trust.opts);
  const size_t before = A();
  trust.poller->tick(t0);
  trust.poller->tick(t0 + std::chrono::seconds(100));
  CHECK_EQ(A(), before);  // nothing probed, ever
  CHECK(trust.healthy(1, t0));
}

// Custom main (not TEST_MAIN): cases need argv[0] to locate mockllama.
int main(int argc, char** argv) {
  mtest::resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

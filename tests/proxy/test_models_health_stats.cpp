// proxy §3 acceptance — control endpoints (llmp-spec §5.1/§5.3): /health is
// proxy liveness (200 even with every backend down), /v1/models serves the
// deduplicated union across backends (registry-driven), and /stats carries
// the §5.3 JSON surface (backends/bindings/queue_depth/recent with the
// pinned record fields).
#include <string>
#include <vector>

#include <llmp/test/test.hpp>

#include "proxy_test.hpp"

using namespace ptest;

TEST(health_is_proxy_liveness) {
  MockProc mock({"--port", "0", "--slots", "1"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 1, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  const Resp up = get_path(c, "/health");
  CHECK_EQ(up.status, 200);
  CHECK_EQ(std::string(resp_json(up).at("status").as_string()), "ok");

  // Every backend down: /health STILL 200 — it reports llmp itself, not the
  // fleet (§5.1; fleet state belongs to /stats).
  env.router().on_health(env.registry().by_name("m")->id, false, "test-down", util::now());
  CHECK_EQ(get_path(c, "/health").status, 200);

  // HEAD /health: head only (§8 relay rules for generated endpoints).
  const std::string raw = raw_request(
      env.port(), "HEAD /health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
  CHECK_CONTAINS(split_http(raw).first, "200");
  CHECK_EQ(split_http(raw).second.size(), 0U);
  cleanup.ok = true;
}

TEST(models_endpoint_is_backend_union) {
  MockProc m1({"--port", "0", "--model", "alpha,shared"});
  MockProc m2({"--port", "0", "--model", "beta,shared"});
  REQUIRE(m1.started() && m2.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&m1, &m2}, .env = &env};
  env.add_backend("b1", m1.port(), 1, 1.0);
  env.add_backend("b2", m2.port(), 1, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  // The registry is normally filled by the app's health poller (llamacpp
  // §3); the harness drives update() the same way the poller would.
  env.models().update(env.registry().by_name("b1")->id, {"alpha", "shared"});
  env.models().update(env.registry().by_name("b2")->id, {"beta", "shared"});

  const Resp r = get_path(c, "/v1/models");
  REQUIRE(r.status == 200);
  const auto j = resp_json(r);
  CHECK_EQ(std::string(j.at("object").as_string()), "list");
  const auto& data = j.at("data");
  CHECK_EQ(data.size(), 3U);  // alpha, shared, beta — deduplicated, first-seen
  std::string ids;
  for (size_t i = 0; i < data.size(); ++i) {
    ids += std::string(data.at(i).at("id").as_string()) + " ";
    CHECK_EQ(std::string(data.at(i).at("object").as_string()), "model");
  }
  CHECK_CONTAINS(ids, "alpha");
  CHECK_CONTAINS(ids, "beta");
  CHECK_CONTAINS(ids, "shared");
  cleanup.ok = true;
}

TEST(stats_endpoint_shape) {
  MockProc mock({"--port", "0", "--slots", "2", "--tokens", "2"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  post_json(c, "/v1/chat/completions", chat_body("stats-me", false));
  const auto stats = wait_stats(env, 1);

  // §5.3 top-level fields.
  for (const char* key : {"backends", "bindings", "queue_depth", "requests_in_flight",
                          "clients_active", "recent"}) {
    CHECK_FALSE(stats.at(key).is_null());
  }
  const auto& b0 = stats.at("backends").at(0);
  CHECK_EQ(std::string(b0.at("name").as_string()), "m");
  CHECK_EQ(json_num(stats, "backends.0.slots"), 2);
  CHECK_EQ(json_num(stats, "backends.0.active"), 0);  // request already done
  CHECK(json_num(stats, "bindings") >= 1);            // one session bound

  // Recent record: pinned per-request fields (§5.3 record keys).
  const auto& rec = stats.at("recent").at(0);
  for (const char* key : {"session", "backend", "status", "tps", "sse_events",
                          "client_aborted", "retried", "t_start", "t_end"})
    CHECK_FALSE(rec.at(key).is_null());
  CHECK_EQ(json_num(stats, "recent.0.status"), 200);
  // Done.tokens lands in the record's sse_events field (status model M3 note:
  // Done has no separate resp_bytes/sse pair). Non-stream: tokens = the
  // usage.completion_tokens the pipeline extracted — mockllama --tokens 2.
  CHECK_EQ(json_num(stats, "recent.0.sse_events"), 2);
  CHECK_CONTAINS(std::string(rec.at("session").as_string()), "p");
  cleanup.ok = true;
}

int main(int argc, char** argv) {
  resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

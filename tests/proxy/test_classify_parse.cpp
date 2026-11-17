// proxy §3 acceptance — routing matrix & body inspection (loopback against
// one mockllama). Routes: methods, trailing slash, query strings, unknown
// paths 404, wrong-method 405+Allow, malformed/oversize/non-object bodies
// 400 (nothing routed), non-JSON content-type with valid JSON still parsed.
#include <string>

#include <llmp/test/test.hpp>

#include "proxy_test.hpp"

using namespace ptest;

namespace {
// "Did anything reach the backend?" oracle: mockllama counts EVERY main-port
// request in requests_total — INCLUDING the /control/state read itself
// (note_request fires in handle_control too). So a poll after N ops reports
// before + N + 1 (the poll self-counts); N == 0 ⇔ delta == 1.
void expect_no_new_backend_requests(http::Client& control, int64_t before) {
  CHECK_EQ(state_int(control, "requests_total") - before, 1);
}
}  // namespace

TEST(route_matrix_and_method_gate) {
  MockProc mock({"--port", "0", "--slots", "2", "--control-port", "0", "--tokens", "3"});
  REQUIRE_MSG(mock.started() && mock.port() > 0, "mockllama did not start");
  REQUIRE(mock.control_port() > 0);
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());
  auto control = mtest::make_client(mock.control_port());

  // GET|HEAD /health → 200 {"status":"ok"} (llmp's own, always).
  const Resp h = get_path(c, "/health");
  CHECK_EQ(h.status, 200);
  CHECK_CONTAINS(h.body, "\"ok\"");
  // HEAD /health → same head, NO body (raw socket: Client surface is GET/POST).
  const std::string head_raw = raw_request(
      env.port(), "HEAD /health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
  const auto [head_head, head_body] = split_http(head_raw);
  CHECK_CONTAINS(head_head, "200");
  CHECK_EQ(head_body.size(), 0U);

  // GET /stats → 200 render_stats shape (§5.3 top-level keys).
  const Resp st = get_path(c, "/stats");
  CHECK_EQ(st.status, 200);
  const auto stj = resp_json(st);
  CHECK(stj.has("backends"));
  CHECK(stj.has("queue_depth"));
  CHECK(stj.has("requests_in_flight"));
  CHECK(stj.has("bindings"));
  CHECK(stj.has("clients_active"));
  CHECK(stj.has("recent"));
  // No PerfModel wired into Deps (the M6a pointer is null here) ⇒ /stats is
  // byte-identical to v0.1.1: the optional "perf" section is ABSENT.
  CHECK_FALSE(stj.has("perf"));

  // POST /v1/chat/completions → proxied (backend answers).
  const Resp ok = post_json(c, "/v1/chat/completions", chat_body("hi", false));
  CHECK_EQ(ok.status, 200);
  CHECK_CONTAINS(ok.body, "tok0");

  // Trailing slash routes the same (pinned interpretation).
  const Resp slash = post_json(c, "/v1/chat/completions/", chat_body("hi", false));
  CHECK_EQ(slash.status, 200);

  // Query string does not break routing (and rides along toward the backend).
  const Resp q = post_json(c, "/v1/completions?foo=bar",
                           R"({"model":"mock-model","prompt":"say","stream":false})");
  CHECK_EQ(q.status, 200);

  // Wrong method → 405 + Allow.
  const Resp get_chat = get_path(c, "/v1/chat/completions");
  CHECK_EQ(get_chat.status, 405);
  CHECK_EQ(std::string(get_chat.headers.get("Allow").value_or("")), "POST");
  const Resp post_models = post_json(c, "/v1/models", "{}");
  CHECK_EQ(post_models.status, 405);
  CHECK_EQ(std::string(post_models.headers.get("Allow").value_or("")), "GET, HEAD");
  const Resp post_health = post_json(c, "/health", "{}");
  CHECK_EQ(post_health.status, 405);

  // Unknown paths → 404 OpenAI-shaped — incl. unknown /v1/* NOT forwarded.
  const int64_t before = state_int(control, "requests_total");
  const Resp nf = post_json(c, "/v1/embeddings", R"({"input":"x"})");
  CHECK_EQ(nf.status, 404);
  CHECK_EQ(err_type(nf), "invalid_request_error");
  expect_no_new_backend_requests(control, before);
  const Resp nf2 = get_path(c, "/totally/unknown");
  CHECK_EQ(nf2.status, 404);

  cleanup.ok = true;
}

TEST(body_errors_400_nothing_routed) {
  MockProc mock({"--port", "0", "--slots", "2", "--control-port", "0"});
  REQUIRE_MSG(mock.started() && mock.port() > 0, "mockllama did not start");
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());
  auto control = mtest::make_client(mock.control_port());

  const int64_t before = state_int(control, "requests_total");

  struct Case { std::string_view body; };
  const Case cases[] = {
      {"{not json"},                         // malformed
      {""},                                  // empty
      {"[1,2,3]"},                           // non-object
      {"42"},                                // non-object scalar
      {R"({"model":"m","stream":true})"},    // chat without messages
      {R"({"model":"m","messages":{}"})"},   // chat: messages not an array
  };
  for (const auto& tc : cases) {
    const Resp r = post_json(c, "/v1/chat/completions", tc.body);
    CHECK_EQ(r.status, 400);
    CHECK_EQ(err_type(r), "invalid_request_error");
  }
  // completions without prompt → 400 as well.
  const Resp cp = post_json(c, "/v1/completions", R"({"model":"m","stream":false})");
  CHECK_EQ(cp.status, 400);
  CHECK_EQ(err_type(cp), "invalid_request_error");

  // NOTHING routed (llmp-spec §6.1): backend saw no additional request.
  expect_no_new_backend_requests(control, before);

  // Non-JSON content-type but VALID JSON body: still parsed + routed (§6
  // inspection is content-type-agnostic).
  http::Headers hdr;
  hdr.add("Content-Type", "text/plain");
  const Resp plain =
      post_json(c, "/v1/chat/completions", chat_body("hello", false), hdr);
  CHECK_EQ(plain.status, 200);

  cleanup.ok = true;
}

TEST(oversize_body_413_parse_guard_400) {
  // Server-side §8 limit: body > --max-body-bytes → 413 (the parse-time
  // max_json_bytes guard is unit-pinned in test_proxy.cpp).
  MockProc mock({"--port", "0", "--slots", "1", "--control-port", "0"});
  REQUIRE_MSG(mock.started() && mock.port() > 0, "mockllama did not start");
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.opts().max_body_bytes = 4096;
  env.add_backend("m", mock.port(), 1, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  const std::string big_body = std::string(R"({"model":"m","messages":[{"role":"user","content":")") +
                               std::string(8192, 'x') + R"("}],"stream":false})";
  const Resp r = post_json(c, "/v1/chat/completions", big_body);
  CHECK_EQ(r.status, 413);  // §8: server-enforced body cap
  cleanup.ok = true;
}

int main(int argc, char** argv) {
  resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

// proxy §3 acceptance — retry semantics (llmp-spec §7.3): a connect failure
// BEFORE the head moves to the next candidate (≤ --retries attempts total,
// failed backends excluded) and the client only sees the good response;
// exhaustion → 502; zero candidates at decision time → 503 llmp_no_backends.
// The mid-stream truncation case (head already sent) runs UNCONDITIONALLY
// since amendment #22 (http.md §2): post_stream delivers the head via
// on_head AT RECEIPT, so the pipeline commits the relay before a mid-stream
// Error can arrive — see test_relay_stream.cpp for the relay-timing pins.
#include <string>

#include <llmp/test/test.hpp>

#include "proxy_test.hpp"

using namespace ptest;

TEST(retry_connect_failure_moves_to_next_backend) {
  MockProc good({"--port", "0", "--slots", "2"});
  MockProc dead({"--fail-connect"});  // reserves a port and REFUSES on it (§2)
  REQUIRE(good.started() && dead.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&good, &dead}, .env = &env};
  env.add_backend("a-dead", dead.port(), 2, 1.0);  // lexicographically first
  env.add_backend("z-good", good.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  const Resp r = post_json(c, "/v1/chat/completions", chat_body("retry-me", false));
  REQUIRE(r.transport_ok);
  CHECK_EQ(r.status, 200);  // the failed attempt is invisible to the client (§7.3)
  CHECK_EQ(std::string(r.headers.get("X-LLMP-Backend").value_or("")), "z-good");

  const auto stats = wait_stats(env, 1);
  CHECK_EQ(json_num(stats, "recent.0.status"), 200);
  CHECK_EQ(json_num(stats, "recent.0.retried"), 1);  // stats flag the retry (§4)
  CHECK_EQ(json_num(stats, "recent.0.upstream_failed"), 0);  // the FINAL attempt succeeded
  cleanup.ok = true;
}

TEST(retry_attempts_exhausted_502) {
  MockProc d1({"--fail-connect"});
  MockProc d2({"--fail-connect"});
  REQUIRE(d1.started() && d2.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&d1, &d2}, .env = &env};
  env.add_backend("d1", d1.port(), 2, 1.0);
  env.add_backend("d2", d2.port(), 2, 1.0);
  env.opts().retries = 2;  // 2 attempts total (§7.3)
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  const Resp r = post_json(c, "/v1/chat/completions", chat_body("doomed", false));
  CHECK_EQ(r.status, 502);  // attempts exhausted with no head received (§5.2)
  CHECK_EQ(err_type(r), "server_error");
  const auto stats = wait_stats(env, 1);
  CHECK_EQ(json_num(stats, "recent.0.status"), 502);
  cleanup.ok = true;
}

TEST(retry_single_backend_down_503_no_backends) {
  MockProc d1({"--fail-connect"});
  REQUIRE(d1.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&d1}, .env = &env};
  env.add_backend("d1", d1.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();  // config says healthy; reality refuses
  auto c = client_for(env.port());

  // One backend only: after the failed attempt excludes it, no candidates
  // remain → §5.2 NoHealthyBackend → 503 llmp_no_backends.
  const Resp r = post_json(c, "/v1/chat/completions", chat_body("nobody home", false));
  CHECK_EQ(r.status, 503);
  CHECK_EQ(err_type(r), "llmp_no_backends");
  cleanup.ok = true;
}

TEST(spec_pinned_mid_stream_truncation) {
  // SPEC (§7.3 + §8; http.md §2 amendment #22): failure mid-stream AFTER the
  // head → NO retry, NO generated error body. The client keeps the backend's
  // 200 head + the events it received, then the stream ENDS (honest partial
  // stream; post_stream returns a terminal Error whose recovery is closing
  // the client stream). Ran env-gated (LLMP_SPEC_PIN) while post_stream lost
  // the head on mid-stream failure; amendment #22 implemented → unconditional.
  MockProc mock({"--port", "0", "--slots", "2", "--fail-after", "2", "--tokens", "8"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  // Backend drops the connection after 2 data events, mid-stream. Spec: the
  // client keeps the 200 head + the 2 events, then EOF — NEVER a generated
  // error body after a head was sent.
  const Sse s = stream_post(c, "/v1/chat/completions", chat_body("truncate-me", true));
  CHECK(s.transport_ok);                    // the stream STARTED (head seen)
  CHECK(s.head_at_receipt);                 // #22: head BEFORE the first chunk
  CHECK_EQ(s.status, 200);                  // head is the backend's, not generated
  CHECK_EQ(s.events.size(), 2U);            // exactly what the backend sent
  CHECK_CONTAINS(s.raw, "tok0");
  CHECK_FALSE(s.done);                      // truncated: no [DONE]
  CHECK(s.raw.find("\"error\"") == std::string::npos);  // no injected error body
  // §7.3: the truncated relay is recorded with the status the client saw
  // (the relayed 200 head — never a llmp-generated 502) and upstream_failed.
  const auto stats = wait_stats(env, 1);
  CHECK_EQ(json_num(stats, "recent.0.status"), 200);
  CHECK_EQ(json_num(stats, "recent.0.upstream_failed"), 1);
  cleanup.ok = true;
}

int main(int argc, char** argv) {
  resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

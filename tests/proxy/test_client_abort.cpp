// proxy §3 acceptance — client hangup (§4.3 step 8 / §8): closing the client
// connection mid-request cancels the upstream read, releases the Lease (the
// next request is admitted promptly), and the stats record flags
// client_aborted with status 499.
//
// The hangup is driven from a RAW socket: the request is sent, then the
// connection is closed while the backend is still generating (before any
// response byte). The pipeline notices via Sink::probe_hangup() on the next
// upstream chunk and tears the relay down.
#include <string>
#include <vector>

#include <llmp/test/test.hpp>

#include "proxy_test.hpp"

using namespace ptest;

TEST(client_abort_midstream_releases_backend) {
  // Slow generator: 40 tokens at 4/s → ~10 s of generation; slots=1 makes
  // lease release observable — the next request only lands quickly if the
  // aborted one gave its slot back.
  MockProc mock({"--port", "0", "--slots", "1", "--speed", "4", "--tokens", "40",
                 "--control-port", "0"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 1, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());
  http::Client ctl = client_for(mock.control_port());

  REQUIRE(raw_send_then_close(env.port(),
                              raw_post_request("/v1/chat/completions", chat_body("abort-me", true)),
                              /*hold_ms=*/1000));

  // The proxy notices the hangup: the record lands with client_aborted + 499.
  const bool noted = wait_until(
      [&] {
        const auto s = stats_json(env);
        return s.at("recent").size() >= 1 && json_num(s, "recent.0.client_aborted") == 1;
      },
      latency(5000));
  REQUIRE(noted);
  const auto stats = stats_json(env);
  CHECK_EQ(json_num(stats, "recent.0.status"), 499);

  // The slot came back: a fresh request completes promptly (the mock keeps
  // the slot for the ~10 s stream otherwise — 40 tokens at 4/s).
  const auto t0 = std::chrono::steady_clock::now();
  const Resp r = post_json(c, "/v1/chat/completions", chat_body("after-abort", false));
  const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t0);
  REQUIRE(r.transport_ok);
  CHECK_EQ(r.status, 200);
  CHECK(took < latency(5000));
  // The mock itself observed its generation die with the connection (§2).
  CHECK(wait_until([&] { return state_int(ctl, "active_requests") == 0; }, latency(5000)));
  cleanup.ok = true;
}

int main(int argc, char** argv) {
  resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

// tests/integration — app-integration §3 test_shutdown (llmp-spec §9):
// SIGTERM while one streamed request is in flight (actively relaying) and a
// second conversation is queued behind it (--queue-timeout 30, so only the
// shutdown path can answer it "promptly").
//
// Shutdown-gap verdict (M5a):
//   * The suspected gap — queued waiters blocking through the whole drain
//     because main() latches router.begin_shutdown() only after serve()
//     returns — did NOT reproduce as described: the proxy composes the
//     wrapper's CancelFn as stop ∨ hangup over the process-global
//     stop_requested (§7.2), which the SIGNAL HANDLER sets, so waiters self-
//     cancel within the ≤ 250 ms slice. The app now ALSO latches the kernel
//     from the maintenance ticker the instant stop_requested is set (§9
//     "503 queued waiters" made kernel-side deterministic, no new thread,
//     §4.4 join order unchanged).
//   * A REAL §9 violation WAS exposed by this test and has been FIXED in
//     http (M5 surface, no API change): http::Client used to route EVERY
//     wait — including the in-flight upstream relay of post_stream — through
//     an abort predicate that ORed util::stop_requested(), truncating
//     in-flight relays within one poll slice of SIGTERM. stop_abort now arms
//     a one-shot FORCE deadline (stop + 30 s, synced with Server::drain's
//     T2 window) — during the grace only the per-request cancel_flag can
//     abort a relay, so §9 "wait in-flight ≤ 30 s" holds and the force path
//     remains the drain window's expiry (forced socket shutdown server-side,
//     force deadline client-side). This test asserts the §9 outcome.

// One thread, RawConn sockets; every real-time bound through test::latency.
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace itest;

std::string filler(int i) {
  std::string s = "shutdown conversation " + std::to_string(i) + ": ";
  while (s.size() < 1150) s += "one-two-three-four-five-six ";
  return s;
}

std::string chat(int i) {
  return "{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\",\"content\":\"" +
         filler(i) + "\"}],\"stream\":true}";
}

}  // namespace

TEST(shutdown_inflight_ends_queued_gets_503_clean_exit) {
  // Long paced stream (100 tok @ 10 t/s ≈ 10 s): c1 is verifiably mid-stream
  // when the SIGTERM lands; its slot keeps c2 queued the whole time.
  MockProc solo{{"--port", "0", "--slots", "1", "--speed", "10", "--tokens", "100"}};
  REQUIRE_MSG(solo.started(), "mockllama spawn failed");

  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "solo=http://127.0.0.1:" + std::to_string(solo.port()) + ",slots=1,speed=2",
      "--queue-timeout", "30",  // generous: a prompt 503 can only be shutdown
      "--health-interval", "0.2",
      "--offline-probe-interval", "0.5",
      "--probe-timeout", "1",
      "--status-interval", "0"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);
  REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
              "backend never came UP:\n" + llmp->log_contents());

  std::unique_ptr<llmp::http::Client> sc;
  const auto stats = [&] { return http_get_json(stats_client(sc, llmp->port()), "/stats"); };

  RawConn c1;
  REQUIRE_MSG(c1.connect(llmp->port()), "client connect failed");
  REQUIRE(c1.post("/v1/chat/completions", chat(1)));
  // Relays verifiably mid-flight: tok20 arrived (~2 s in), [DONE] is ~8 s away.
  REQUIRE_MSG(c1.await_body([&](const std::string& b) {
                return b.find("tok20") != std::string::npos;
              },
              latency(15000)),
              "c1 stream never started flowing");
  REQUIRE(c1.await_head(latency(100)));
  CHECK_EQ(c1.header("X-LLMP-Backend"), std::string("solo"));

  RawConn c2;
  REQUIRE_MSG(c2.connect(llmp->port()), "client connect failed");
  REQUIRE(c2.post("/v1/chat/completions", chat(2)));
  REQUIRE_MSG(wait_until([&] { return json_num(stats(), "queue_depth") == 1; },
                          latency(8000)),
              "c2 never queued behind c1:\n" + llmp->log_contents());

  // ---- SIGTERM (§9: stop accept, 503 queued waiters, drain ≤ 30 s).
  const auto t_term = std::chrono::steady_clock::now();
  llmp->send_stop();

  // (2) queued waiter → 503 promptly: kernel latch (ticker) or the wrapper's
  // stop-flag slice, both Reject::Shutdown → 503 server_error — provably
  // before its 30 s queue timeout.
  REQUIRE_MSG(c2.await_head(latency(4000)),
              "c2 never answered after SIGTERM:\n" + llmp->log_contents());
  const long long c2_ms = static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t_term)
          .count());
  CHECK_EQ(c2.status(), 503);
  CHECK_TRUE(c2_ms <= latency(2500).count());  // ≤ slice/wake + write + slack
  CHECK_TRUE(c2_ms < 30000);                   // NOT its queue timeout
  REQUIRE_MSG(c2.await_complete(latency(4000)),
              "503 body framing never completed");  // head ≠ body: the JSON
                                                    // may arrive a packet later
  const auto rej = llmp::json::parse(c2.body());
  const Value* rej_v = std::get_if<Value>(&rej);
  REQUIRE_MSG(rej_v != nullptr, "503 body is not JSON");
  CHECK_EQ(std::string(rej_v->at("error").at("type").as_string()),
           std::string("server_error"));

  // (1) in-flight stream COMPLETES within the §9 grace — http::Client honors
  // process stop only after the 30 s drain-grace deadline (client.cpp
  // stop_abort, the implemented M5b fix for the §9 violation this test
  // exposed), so SIGTERM costs no tokens: ~8 s of stream remain at the kill
  // point and all must arrive, [DONE] included.
  CHECK_TRUE(c1.await_complete(latency(15000)));
  CHECK_EQ(c1.status(), 200);
  CHECK_TRUE(c1.body().find("tok20") != std::string::npos);
  CHECK_TRUE(c1.body().find("tok99") != std::string::npos);    // all 100 tokens
  CHECK_TRUE(c1.body().find("[DONE]") != std::string::npos);   // §9 completes
  const long long c1_ms = static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t_term)
          .count());
  // Not truncated at the signal (drift-free mock pacing: ≥6 s remained of the
  // ~8 s), and inside the 30 s force deadline.
  CHECK_TRUE(static_cast<double>(c1_ms) >= 6000.0 / llmp::test::slack());
  CHECK_TRUE(c1_ms < 30000 + latency(2000).count());

  // (3) graceful exit well inside the §9 30 s grace.
  const int code = llmp->wait_exit(30000 + static_cast<int>(latency(5000).count()));
  const long long exit_ms = static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t_term)
          .count());
  CHECK_EQ(code, 0);
  CHECK_TRUE(exit_ms < 30000 + latency(5000).count());
  CHECK_TRUE(!llmp->alive());

  // (4)+(5) sanitizer-clean retirement with the §1.6 Shutdown line.
  const std::string log = llmp->log_contents();
  CHECK_TRUE(log.find("AddressSanitizer") == std::string::npos);
  CHECK_TRUE(log.find("runtime error") == std::string::npos);  // UBSan
  CHECK_TRUE(log.find("Shutdown: all workers joined") != std::string::npos);
  CHECK_TRUE(log.find("exited cleanly") != std::string::npos);

  CHECK_EQ(solo.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

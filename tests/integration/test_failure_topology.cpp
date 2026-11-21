// tests/integration — app-integration §3 test_failure_topology (llmp-spec §7.3/§7.4):
//
// (a) Mid-stream SIGKILL: the affected client sees a truncated SSE stream
//     (200 head + partial tokens + EOF — llmp invents no in-band error event,
//     §7.3), the two healthy backends finish their streams untouched, /stats
//     marks the killed backend Unhealthy with a non-empty last_error, its
//     affinity bindings are evicted (3 → 2, §7.4 BackendDown), fresh traffic
//     routes around it, and a restart on the SAME port rejoins Healthy as a
//     cold backend — after which the §7.1 scorer (warm penalty on alpha and
//     charlie inside --cache-reserve; none on the un-reserved rejoiner) puts
//     the next fresh conversation on bravo deterministically.
//
// (b) SIGKILL while a request waits on the killed backend's BOUND queue:
//     c1 occupies aaa's only slot (parked after its head by --hold); zzz's
//     two slots are parked with held dummy chats; c2 extends c1's
//     conversation so it queues BOUND to aaa. Killing aaa then walks §7.3 in
//     full: c1's stream (head already committed) is truncated with no retry;
//     c2 either wakes into the freed slot and its forward is refused
//     (before-head → mark unhealthy → retry with aaa excluded) or waits per
//     the unhealthy-bound-waiter rule — either way the retry has nowhere to
//     go because zzz is slot-full, so c2 keeps waiting until --queue-timeout
//     and gets 429 + `Retry-After: 1` + error type llmp_queue_timeout. The
//     convergence is what makes this race-free: both spec branches end in
//     the same observable 429, and zzz never receives a third chat.
//
// All choreography runs on one thread over RawConn sockets; every release is
// control-plane driven; no timing assertion except the ≥/≤ bounds around the
// §7.3 wait semantics (both through latency() slack on the upper bound).
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace itest;

// >1024 canonical bytes → the conversation owns its first checkpoint block,
// so a turn-2 extension of the same prefix resolves to the same session.
std::string filler(int i) {
  std::string s = "topology conversation " + std::to_string(i) + ": ";
  while (s.size() < 1150) s += "one-two-three-four-five-six ";
  return s;
}

std::string chat(int i, bool turn2) {
  std::string body =
      "{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\",\"content\":\"" +
      filler(i) + "\"}";
  if (turn2)
    body += ",{\"role\":\"assistant\",\"content\":\"ack " + std::to_string(i) +
            "\"},{\"role\":\"user\",\"content\":\"follow-up " + std::to_string(i) + "\"}";
  body += "],\"stream\":true}";
  return body;
}

void post_stream(RawConn& c, uint16_t port, const std::string& body) {
  REQUIRE_MSG(c.connect(port), "client connect failed");
  REQUIRE(c.post("/v1/chat/completions", body));
}

}  // namespace

TEST(failure_topology_mid_stream_kill) {
  MockProc alpha{{"--port", "0", "--slots", "1", "--speed", "2", "--tokens", "8"}};
  const int bravo_port = llmp::test::LoopbackPort();
  MockProc bravo{{"--port", std::to_string(bravo_port), "--slots", "1", "--speed", "2",
                  "--tokens", "8"}};
  MockProc charlie{{"--port", "0", "--slots", "1", "--speed", "2", "--tokens", "8"}};
  REQUIRE(alpha.started() && bravo.started() && charlie.started());
  REQUIRE_MSG(bravo.port() == static_cast<uint16_t>(bravo_port),
              "bravo lost its fixed port");

  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "alpha=http://127.0.0.1:" + std::to_string(alpha.port()) + ",slots=1,speed=2",
      "--backend",
      "bravo=http://127.0.0.1:" + std::to_string(bravo.port()) + ",slots=1,speed=2",
      "--backend",
      "charlie=http://127.0.0.1:" + std::to_string(charlie.port()) + ",slots=1,speed=2",
      "--health-interval", "0.2",
      "--offline-probe-interval", "0.5",
      "--probe-timeout", "1",
      "--queue-timeout", "30",
      "--cache-reserve", "300",  // warm penalty stays on across the restart
      "--status-interval", "0"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);
  REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
              "backends never came UP:\n" + llmp->log_contents());

  std::unique_ptr<llmp::http::Client> sc;
  const auto stats = [&] { return http_get_json(stats_client(sc, llmp->port()), "/stats"); };
  const auto backend_int = [&](std::string_view name, std::string_view field) -> int64_t {
    const Value st = stats();
    const Value* b = stats_backend(st, name);
    if (!b) return -1;
    const Value& v = b->at(std::string(field));
    if (v.is_bool()) return v.as_bool() ? 1 : 0;
    return v.is_number() ? v.as_int(-1) : -1;
  };
  const auto backend_str = [&](std::string_view name, std::string_view field) -> std::string {
    const Value st = stats();
    const Value* b = stats_backend(st, name);
    return b ? std::string(b->at(std::string(field)).as_string()) : std::string();
  };

  // Three fresh conversations, staged one admission at a time so equal-speed
  // tie-breaks resolve in send order: alpha → bravo → charlie (§7.1: fewer
  // active → LRU → name).
  RawConn ca, cb, cc;
  post_stream(ca, llmp->port(), chat(1, false));
  REQUIRE(wait_until([&] { return backend_int("alpha", "active") == 1; }, latency(8000)));
  post_stream(cb, llmp->port(), chat(2, false));
  REQUIRE(wait_until([&] { return backend_int("bravo", "active") == 1; }, latency(8000)));
  post_stream(cc, llmp->port(), chat(3, false));
  REQUIRE(wait_until([&] { return backend_int("charlie", "active") == 1; }, latency(8000)));
  REQUIRE(ca.await_head(latency(8000)));
  REQUIRE(cb.await_head(latency(8000)));
  REQUIRE(cc.await_head(latency(8000)));
  CHECK_EQ(ca.header("X-LLMP-Backend"), std::string("alpha"));
  CHECK_EQ(cb.header("X-LLMP-Backend"), std::string("bravo"));
  CHECK_EQ(cc.header("X-LLMP-Backend"), std::string("charlie"));

  // Kill bravo once its relayed stream is verifiably mid-flight.
  REQUIRE_MSG(cb.await_body([&](const std::string& b) {
                return b.find("tok2") != std::string::npos;
              },
              latency(15000)),
              "bravo stream never started flowing");
  bravo.kill_now();

  // §7.3 after-head failure: truncated stream — head was 200, tokens arrived,
  // no llmp-invented error event, and llmp hangs up on the client (its own
  // chunked framing (§8) may terminate cleanly; the missing [DONE] is the
  // truncation signal, the close is §7.3 "close client stream").
  CHECK_TRUE(cb.await_complete(latency(10000)));
  CHECK_EQ(cb.status(), 200);
  CHECK_TRUE(cb.body().find("tok2") != std::string::npos);
  CHECK_TRUE(cb.body().find("[DONE]") == std::string::npos);

  // The other two streams are untouched: every token + clean [DONE].
  CHECK_TRUE(ca.await_complete(latency(30000)));
  CHECK_TRUE(ca.body().find("tok7") != std::string::npos);
  CHECK_TRUE(ca.body().find("[DONE]") != std::string::npos);
  CHECK_TRUE(cc.await_complete(latency(30000)));
  CHECK_TRUE(cc.body().find("tok7") != std::string::npos);
  CHECK_TRUE(cc.body().find("[DONE]") != std::string::npos);

  // §7.4: probes (0.2 s healthy interval, 1 s timeout) mark bravo Unhealthy
  // with a recorded last_error; the survivors stay Healthy.
  REQUIRE_MSG(wait_until([&] { return backend_int("bravo", "healthy") == 0; },
                          latency(10000)),
              "bravo never marked Unhealthy:\n" + llmp->log_contents());
  CHECK_TRUE(!backend_str("bravo", "last_error").empty());
  CHECK_EQ(backend_int("alpha", "healthy"), 1);
  CHECK_EQ(backend_int("charlie", "healthy"), 1);

  // §7.4 BackendDown: bravo's affinity bindings died with its cache → the
  // three session bindings drop to exactly the two survivors.
  REQUIRE_MSG(wait_until([&] { return json_num(stats(), "bindings") == 2; }, latency(5000)),
              "bindings did not drop to 2");

  // Traffic routes around the dead backend while it is Unhealthy.
  RawConn cf;
  post_stream(cf, llmp->port(), chat(4, false));
  REQUIRE(cf.await_head(latency(8000)));
  CHECK_EQ(cf.status(), 200);
  const std::string fb = cf.header("X-LLMP-Backend");
  CHECK_TRUE(fb == "alpha" || fb == "charlie");
  cf.close();  // hang up; llmp cleans the abort up on its own

  // Restart bravo on the same port → automatic rejoin (offline probes 0.5 s).
  MockProc bravo2{{"--port", std::to_string(bravo_port), "--slots", "1", "--speed", "2",
                   "--tokens", "8"}};
  REQUIRE(bravo2.started() && bravo2.port() == static_cast<uint16_t>(bravo_port));
  REQUIRE_MSG(wait_until([&] { return backend_int("bravo", "healthy") == 1; },
                          latency(15000)),
              "bravo never rejoined Healthy:\n" + llmp->log_contents());

  // §7.4 "admitted as a cold backend (no warm reservation)": alpha and
  // charlie still carry warm holders inside the 300 s reserve window and are
  // penalized; bravo is un-penalized at equal speed → bravo wins outright.
  RawConn cg;
  post_stream(cg, llmp->port(), chat(5, false));
  REQUIRE(cg.await_head(latency(8000)));
  CHECK_EQ(cg.status(), 200);
  CHECK_EQ(cg.header("X-LLMP-Backend"), std::string("bravo"));
  CHECK_TRUE(cg.await_complete(latency(30000)));
  CHECK_TRUE(cg.body().find("[DONE]") != std::string::npos);

  CHECK_EQ(llmp->terminate(), 0);
}

TEST(failure_topology_kill_during_queue_wait) {
  // aaa: one slot, c1 parked after its head (--hold). zzz: two slots, both
  // parked with held dummies → provably no forwarding target exists once
  // aaa dies.
  MockProc aaa{{"--port", "0", "--slots", "1", "--speed", "2", "--tokens", "8",
                "--hold", "--control-port", "0"}};
  MockProc zzz{{"--port", "0", "--slots", "2", "--speed", "2", "--tokens", "8",
                "--hold", "--control-port", "0"}};
  REQUIRE(aaa.started() && zzz.started());
  const std::unique_ptr<llmp::http::Client> aaa_ctrl = make_client_ptr(aaa.control_port());
  const std::unique_ptr<llmp::http::Client> zzz_ctrl = make_client_ptr(zzz.control_port());

  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "aaa=http://127.0.0.1:" + std::to_string(aaa.port()) + ",slots=1,speed=2",
      "--backend",
      "zzz=http://127.0.0.1:" + std::to_string(zzz.port()) + ",slots=2,speed=2",
      "--queue-timeout", "4",
      "--health-interval", "0.2",
      "--offline-probe-interval", "0.5",
      "--probe-timeout", "1",
      "--status-interval", "0"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);
  REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
              "backends never came UP:\n" + llmp->log_contents());

  std::unique_ptr<llmp::http::Client> sc;
  const auto stats = [&] { return http_get_json(stats_client(sc, llmp->port()), "/stats"); };

  // c1: fresh conversation → aaa (equal scores, tie-break fewer-active →
  // LRU → name: "aaa" wins, §7.1). --hold parks c1 AFTER its head, so its
  // kill lands mid-stream (committed → no retry) while the slot stays busy.
  RawConn c1;
  post_stream(c1, llmp->port(), chat(7, false));
  REQUIRE_MSG(wait_until([&] { return state_int(*aaa_ctrl, "active_requests") == 1; },
                          latency(8000)),
              "c1 never admitted to aaa");
  REQUIRE_MSG(wait_until([&] { return state_int(*aaa_ctrl, "held_requests") == 1; },
                          latency(8000)),
              "c1 never parked at aaa");
  REQUIRE(c1.await_head(latency(8000)));  // head is out before the park
  CHECK_EQ(c1.header("X-LLMP-Backend"), std::string("aaa"));

  // Park zzz's two slots with held dummy chats so that after aaa dies there
  // is provably nowhere for c2 (or c1) to be forwarded: every retry path
  // converges on queue-waiting instead of a racy successful spill.
  RawConn d1, d2;
  post_stream(d1, llmp->port(), chat(11, false));
  REQUIRE_MSG(wait_until([&] { return state_int(*zzz_ctrl, "active_requests") == 1; },
                          latency(8000)),
              "d1 never parked on zzz");
  post_stream(d2, llmp->port(), chat(12, false));
  REQUIRE_MSG(wait_until([&] { return state_int(*zzz_ctrl, "active_requests") == 2; },
                          latency(8000)),
              "d2 never parked on zzz");
  REQUIRE_MSG(wait_until([&] { return state_int(*zzz_ctrl, "held_requests") == 2; },
                          latency(8000)),
              "dummies never both parked");

  // c2 extends c1's conversation (shared first checkpoint → same session,
  // affinity-bound to aaa). No slot free → it queues on aaa's bound queue.
  RawConn c2;
  post_stream(c2, llmp->port(), chat(7, true));
  REQUIRE_MSG(wait_until([&] { return json_num(stats(), "queue_depth") == 1; },
                          latency(8000)),
              "c2 never queued behind c1 on aaa");

  // Fingerprints of zzz's slot prompts, taken before aaa dies: exactly the
  // two parked dummies. Must survive the whole scenario unchanged.
  auto slot_hashes = [&](llmp::http::Client& ctrl) {
    const Value st = get_json(ctrl, "/control/state");
    std::vector<std::string> h;
    const Value& sl = st.at("slots");
    for (const Value& s : sl.elems())
      h.push_back(std::string(s.at("prompt_hash").as_string()));
    std::sort(h.begin(), h.end());
    return h;
  };
  const std::vector<std::string> hashes_before = slot_hashes(*zzz_ctrl);

  // Kill aaa: c1 committed mid-stream; c2 queued bound; zzz full of dummies.
  const auto t_kill = std::chrono::steady_clock::now();
  aaa.kill_now();

  // c1: after-head failure → truncated stream, NO retry (§7.3): the head
  // stays aaa's, [DONE] never arrives, llmp ends its own chunked framing.
  CHECK_TRUE(c1.await_complete(latency(10000)));
  CHECK_EQ(c1.status(), 200);
  CHECK_EQ(c1.header("X-LLMP-Backend"), std::string("aaa"));
  CHECK_TRUE(c1.body().find("[DONE]") == std::string::npos);

  // c2: bound waiter on the dead backend — §7.3 policy Wait: it keeps
  // waiting until --queue-timeout, then gets 429 + Retry-After: 1. It must
  // NOT be rejected at the instant of the kill (≥ 1 s past it) and must not
  // linger past the timeout budget (+ slack).
  REQUIRE_MSG(c2.await_head(latency(20000)),
              "c2 never rejected:\n" + llmp->log_contents());
  // await_head only guarantees the HEAD; on Linux loopback the 429 body can
  // ride a second segment (macOS coalesces them). Complete the framing before
  // touching body() or the JSON parse races the arrival.
  REQUIRE_MSG(c2.await_complete(latency(5000)),
              "429 framing never completed");
  const long long elapsed_ms = static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t_kill)
          .count());
  CHECK_EQ(c2.status(), 429);
  CHECK_TRUE(elapsed_ms >= 1000);
  CHECK_TRUE(static_cast<long long>(latency(8000).count()) >= elapsed_ms);
  CHECK_EQ(c2.header("Retry-After"), std::string("1"));
  const auto rej = llmp::json::parse(c2.body());
  const Value* rej_v = std::get_if<Value>(&rej);
  REQUIRE_MSG(rej_v != nullptr, "429 body is not JSON");
  CHECK_EQ(std::string(rej_v->at("error").at("type").as_string()),
           std::string("llmp_queue_timeout"));

  // zzz received no third chat: its per-slot prompt fingerprints (the two
  // parked dummies) are still exactly what they were when aaa died — a
  // forwarded c2 would have overwritten one slot's prompt. (requests_total
  // also counts /models and /slots polling, so the slot fingerprints are
  // the precise chat-arrival evidence; c2's own 429 above already proves it
  // was never served.)
  const std::vector<std::string> hashes_after = slot_hashes(*zzz_ctrl);
  CHECK_TRUE(hashes_before == hashes_after);

  // aaa ends up Unhealthy (probe-driven) and the queue is drained.
  std::unique_ptr<llmp::http::Client> sc2;
  REQUIRE_MSG(wait_until(
                  [&] {
                    const Value st = http_get_json(stats_client(sc2, llmp->port()), "/stats");
                    const Value* b = stats_backend(st, "aaa");
                    return b && !b->at("healthy").as_bool(true) &&
                           json_num(st, "queue_depth") == 0;
                  },
                  latency(10000)),
              "aaa/queue never settled:\n" + llmp->log_contents());

  // Release the parked dummies so both streams land clean and llmp's
  // graceful shutdown (§9) has nothing in flight left behind.
  release_held(*zzz_ctrl, 2);
  CHECK_TRUE(d1.await_complete(latency(30000)));
  CHECK_TRUE(d1.body().find("[DONE]") != std::string::npos);
  CHECK_TRUE(d2.await_complete(latency(30000)));
  CHECK_TRUE(d2.body().find("[DONE]") != std::string::npos);

  CHECK_EQ(llmp->terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

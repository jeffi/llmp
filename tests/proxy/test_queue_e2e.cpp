// proxy §3 acceptance — queue behavior end-to-end (llmp-spec §7.2/§5.2):
// a bound agent whose backend is full WAITS (never spills), a queue timeout
// surfaces as 429 + Retry-After: 1 + llmp_queue_timeout, --bound-full-policy
// Spill routes elsewhere, Reject answers 429 immediately, and the backlog is
// visible in /stats queue_depth.
//
// Oracle note: mockllama's requests_total counts /control/state POLLS too
// (§2), so every check uses a baseline captured immediately before a single
// poll (no_new_backend_requests) or gates on held_requests (poll-free).
//
// Lifetime note: every object a worker thread touches (clients, response
// slots, the threads vector) is declared BEFORE the Cleanup guard — the
// guard joins last, so nothing it joins can be destroyed mid-flight.
#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include <llmp/test/test.hpp>

#include "proxy_test.hpp"

using namespace ptest;

namespace {

std::string prefix_body(char seed, bool extra_turn) {
  if (extra_turn)
    return chat_body_msgs({{"system", std::string(1400, seed)},
                           {"user", "one"}, {"assistant", "r"}, {"user", "two"}}, true);
  return chat_body_msgs({{"system", std::string(1400, seed)}, {"user", "one"}}, true);
}

}  // namespace

TEST(queue_bound_full_waits_then_times_out_429) {
  MockProc b1({"--port", "0", "--slots", "1", "--hold", "--control-port", "0"});
  MockProc b2({"--port", "0", "--slots", "2", "--hold", "--control-port", "0"});
  REQUIRE(b1.started() && b2.started());
  ProxyEnv env;
  std::vector<std::thread> threads;
  http::Client ctl1 = client_for(b1.control_port());
  http::Client ctl2 = client_for(b2.control_port());
  Resp r2;
  std::atomic<bool> r2_done{false};
  Cleanup cleanup{.mocks = {&b1, &b2}, .env = &env, .threads = &threads};
  env.add_backend("b1", b1.port(), 1, 1.0);
  env.add_backend("b2", b2.port(), 2, 1.0);
  // Slack-scaled fuse (issue #1, signature A). The queue_timeout is part of
  // this case's real-time contract: the waiter must OUTLIVE the whole
  // observation window below (the latency(80) spill-check sleep plus two
  // control-plane HTTP polls), and that window is latency()-scaled while the
  // kernel expires the ticket on absolute wall time at 250 ms slice
  // boundaries (router_wait.cpp §4.4). A fixed 300 ms fuse was shorter than
  // the window from slack 4 up (latency(80) alone is 320/641 ms at slack 4/8)
  // → the ticket legitimately 429'd before the queue_depth check started,
  // and the gauge — honest at source (§5.3) — correctly read 0 forever.
  env.opts().queue_timeout = util::Duration{llmp::test::latency(1000)};
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  // Turn 1 binds the session to b1 and parks there (held).
  threads.emplace_back([&env] {
    auto c1 = client_for(env.port());
    stream_post(c1, "/v1/chat/completions", prefix_body('k', false));
  });
  REQUIRE(wait_until([&] { return state_int(ctl1, "held_requests") == 1; }, latency(5000)));

  // Turn 2: same prefix chain → bound b1 → FULL → must QUEUE (not spill).
  const int64_t b2_seen = state_int(ctl2, "requests_total");  // baseline (poll counted)
  threads.emplace_back([&env, &r2, &r2_done] {
    auto c2 = client_for(env.port());
    r2 = post_json(c2, "/v1/chat/completions", prefix_body('k', true));
    r2_done.store(true);
  });
  REQUIRE(wait_until([&] { return env.router().queued_total() > 0; }, latency(3000)));
  std::this_thread::sleep_for(latency(80));  // let a (wrong) spill land if it will
  CHECK(no_new_backend_requests(ctl2, b2_seen));  // waiting, NOT spilling (§7.2)
  // Backlog visible in /stats (§5.3 queue_depth).
  CHECK(wait_until([&] { return json_num(stats_json(env), "queue_depth") >= 1; }, latency(3000)));

  // queue_timeout (300 ms) elapses → 429 with llmp-spec §5.2's exact shape.
  REQUIRE(wait_until([&] { return r2_done.load(); }, latency(5000)));
  CHECK_EQ(r2.status, 429);
  CHECK_EQ(err_type(r2), "llmp_queue_timeout");
  CHECK_EQ(std::string(r2.headers.get("Retry-After").value_or("")), "1");
  release_held(ctl1, 50);
  cleanup.ok = true;
}

TEST(queue_bound_full_policy_reject_is_immediate_429) {
  MockProc b1({"--port", "0", "--slots", "1", "--hold", "--control-port", "0"});
  REQUIRE(b1.started());
  ProxyEnv env;
  std::vector<std::thread> threads;
  http::Client ctl1 = client_for(b1.control_port());
  Cleanup cleanup{.mocks = {&b1}, .env = &env, .threads = &threads};
  env.add_backend("b1", b1.port(), 1, 1.0);
  env.opts().bound_full_policy = util::BoundFullPolicy::Reject;
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  threads.emplace_back([&env] {
    auto c1 = client_for(env.port());
    stream_post(c1, "/v1/chat/completions", prefix_body('m', false));
  });
  REQUIRE(wait_until([&] { return state_int(ctl1, "held_requests") == 1; }, latency(5000)));

  const auto t0 = std::chrono::steady_clock::now();
  const Resp r = post_json(c, "/v1/chat/completions", prefix_body('m', true));
  const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t0);
  CHECK_EQ(r.status, 429);  // Reject: answered at decision time, no waiting (§7.2)
  CHECK_EQ(err_type(r), "llmp_queue_timeout");
  CHECK_EQ(std::string(r.headers.get("Retry-After").value_or("")), "1");
  CHECK(took < latency(2000));
  release_held(ctl1, 50);
  cleanup.ok = true;
}

TEST(queue_bound_full_policy_spill_lands_elsewhere) {
  MockProc b1({"--port", "0", "--slots", "1", "--hold", "--control-port", "0"});
  MockProc b2({"--port", "0", "--slots", "2", "--control-port", "0"});
  REQUIRE(b1.started() && b2.started());
  ProxyEnv env;
  std::vector<std::thread> threads;
  http::Client ctl1 = client_for(b1.control_port());
  http::Client ctl2 = client_for(b2.control_port());
  Cleanup cleanup{.mocks = {&b1, &b2}, .env = &env, .threads = &threads};
  env.add_backend("b1", b1.port(), 1, 1.0);
  env.add_backend("b2", b2.port(), 2, 1.0);
  env.opts().bound_full_policy = util::BoundFullPolicy::Spill;
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  threads.emplace_back([&env] {
    auto c1 = client_for(env.port());
    stream_post(c1, "/v1/chat/completions", prefix_body('s', false));
  });
  REQUIRE(wait_until([&] { return state_int(ctl1, "held_requests") == 1; }, latency(5000)));

  // Spill: bound b1 is full → the follow-up goes to another backend NOW.
  const int64_t b2_seen = state_int(ctl2, "requests_total");  // baseline (poll counted)
  const Resp r = post_json(c, "/v1/chat/completions", prefix_body('s', true));
  CHECK_EQ(r.status, 200);
  CHECK_EQ(std::string(r.headers.get("X-LLMP-Backend").value_or("")), "b2");
  CHECK_EQ(state_int(ctl2, "requests_total"), b2_seen + 2);  // spill chat + this poll
  release_held(ctl1, 50);
  cleanup.ok = true;
}

int main(int argc, char** argv) {
  resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

// proxy §3 acceptance — prefix affinity end-to-end: a warm follow-up queues
// AT the full warm backend and lands there when a slot frees (§7.2 Wait),
// spill when the bound backend goes down, cold traffic spreads, and a
// compacted conversation resolves as a NEW session (§6/§7.4).
//
// Choreography: mockllama --hold parks EVERY request after the head until
// /control/release; those turns use stream:true so the head arrives and the
// hold stays observable. Oracle discipline (§2): /control/state polls count
// in requests_total — gates use the poll-free fields held_requests /
// active_requests, and counting checks poll exactly once after a baseline.
//
// Lifetime discipline: every object a worker thread touches is declared
// BEFORE the Cleanup guard (which joins last) — see proxy_test.hpp.
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <llmp/core/affinity.hpp>
#include <llmp/core/digest.hpp>
#include <llmp/test/test.hpp>

#include "proxy_test.hpp"

using namespace ptest;

namespace {

std::string backend_name(ProxyEnv& env, core::BackendId id) {
  auto* b = env.registry().by_id(id);
  return b ? b->cfg.name : "<none>";
}

core::PromptDigest digest_of(std::string_view body) {
  auto p = json::parse(body);
  REQUIRE(std::holds_alternative<json::Value>(p));
  return core::make_digest(std::get<json::Value>(p), 1024);
}

// Waits until the affinity index resolves `d` (exact or prefix-ancestor) to
// the backend called `name`.
void wait_resolved(ProxyEnv& env, const core::PromptDigest& d, std::string_view name) {
  const bool ok = wait_until(
      [&] {
        const auto hit = env.affinity().resolve(d, util::now());
        return hit && backend_name(env, hit->backend) == name;
      },
      latency(5000));
  const auto hit = env.affinity().resolve(d, util::now());
  std::cout << "  resolved to <" << (hit ? backend_name(env, hit->backend) : "<nothing>")
            << ">, wanted <" << name << ">\n";
  REQUIRE(ok);
}

// Precompute a turn (body + digest) purely: shared-state-free so worker
// threads can capture the strings by value with no races.
struct Turn {
  std::string body;
  core::PromptDigest digest;
};
Turn make_turn(const std::string& seed, int turns) {
  std::vector<std::pair<std::string, std::string>> msgs;
  msgs.emplace_back("system", seed + " persona " + std::string(2600, 'z'));
  for (int i = 1; i <= turns; ++i)
    msgs.emplace_back("user", seed + " turn " + std::to_string(i) + " " +
                      std::string(200, 'x'));
  Turn t;
  t.body = chat_body_msgs(msgs, true);
  t.digest = digest_of(t.body);
  return t;
}

// One conversation agent with a long stable prefix (≫ prefix_block so every
// turn shares chain checkpoints, §6.2); each turn() completes a streamed
// request (held mocks block until released). MAIN-THREAD use only.
struct Agent {
  std::string seed;
  std::vector<std::pair<std::string, std::string>> msgs;
  std::string last_body;
  core::PromptDigest last_digest{};
  int n = 0;

  explicit Agent(std::string s) : seed(std::move(s)) {
    msgs.emplace_back("system", seed + " persona " + std::string(2600, 'z'));
  }
  // Prepare the next turn's body + digest (call on the MAIN thread before
  // spawning the sender, so wait_resolved never races the worker).
  void prepare_next() {
    msgs.emplace_back("user", seed + " turn " + std::to_string(++n) + " " +
                               std::string(200, 'x'));
    last_body = chat_body_msgs(msgs, true);
    last_digest = digest_of(last_body);
  }
  // Send the prepared turn (safe on a worker thread: no REQUIRE/throw — an
  // escaping exception in a std::thread aborts the process; the main thread's
  // wait_resolved and final checks catch problems instead).
  void turn_send(http::Client& c) {
    const Sse s = stream_post(c, "/v1/chat/completions", last_body);
    CHECK(s.transport_ok);
    CHECK_EQ(s.status, 200);
  }
  // Synchronous main-thread turn.
  void turn(http::Client& c) {
    prepare_next();
    turn_send(c);
  }
};

}  // namespace

TEST(affinity_warm_followup_queues_at_full_backend_then_lands) {
  MockProc b1({"--port", "0", "--slots", "1", "--hold", "--control-port", "0"});
  MockProc b2({"--port", "0", "--slots", "2", "--hold", "--control-port", "0"});
  REQUIRE(b1.started() && b2.started());
  ProxyEnv env;
  std::vector<std::thread> threads;
  http::Client ctl1 = client_for(b1.control_port());
  http::Client ctl2 = client_for(b2.control_port());
  Cleanup cleanup{.mocks = {&b1, &b2}, .env = &env, .threads = &threads};
  env.add_backend("b1", b1.port(), 1, 1.0);
  env.add_backend("b2", b2.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();

  // 1. Cold turn binds (equal scores → tie-break → "b1"). Binding lands at
  //    admit time, so it is observable while the request is still held.
  const Turn a1 = make_turn("agent-A", 1);
  threads.emplace_back([&env, body = a1.body] {
    auto c1 = client_for(env.port());
    stream_post(c1, "/v1/chat/completions", body);
  });
  REQUIRE(wait_until([&] { return state_int(ctl1, "held_requests") == 1; }, latency(5000)));
  wait_resolved(env, a1.digest, "b1");

  // 2. Warm follow-up while b1 is slot-full with a's own held request:
  //    bound_full=Wait keeps it QUEUED — never spilled to the idle b2.
  const int64_t b2_seen = state_int(ctl2, "requests_total");  // baseline
  const Turn a2 = make_turn("agent-A", 2);
  threads.emplace_back([&env, body = a2.body] {
    auto c2 = client_for(env.port());
    stream_post(c2, "/v1/chat/completions", body);
  });
  REQUIRE(wait_until([&] { return env.router().queued_total() > 0; }, latency(3000)));
  std::this_thread::sleep_for(latency(80));  // let a (wrong) spill land if it will
  CHECK_EQ(state_int(ctl1, "held_requests"), 1);   // still only turn 1 at b1
  CHECK(no_new_backend_requests(ctl2, b2_seen));   // waiting, NOT spilling (§7.2)

  // 3. An unrelated cold agent with b1 full goes to b2.
  const Turn bb1 = make_turn("agent-B", 1);
  threads.emplace_back([&env, body = bb1.body] {
    auto cb = client_for(env.port());
    stream_post(cb, "/v1/chat/completions", body);
  });
  REQUIRE(wait_until([&] { return state_int(ctl2, "held_requests") == 1; }, latency(5000)));
  wait_resolved(env, bb1.digest, "b2");

  // 4. Free b1's slot: the queue head (a's warm turn) is admitted THERE.
  // Gate on HELD (parked, releasable), not ACTIVE (arrived): between the
  // mock's inflight++ and park_until_release's held.push_back sits parse →
  // slot-pick → head-write — a window that load stretches. Releasing against
  // active==1 can race the still-empty held deque, the release matches 0,
  // a2 parks forever, and the join below deadlocks (observed on Linux).
  release_held(ctl1, 1);
  REQUIRE_MSG(wait_until([&] { return state_int(ctl1, "held_requests") == 1; },
                          latency(5000)),
              "queued turn never parked at b1");
  CHECK_EQ(state_int(ctl1, "active_requests"), 1);  // a2 landed on b1 (§7.2)
  const int64_t b2_after = state_int(ctl2, "requests_total");  // fresh baseline
  CHECK(no_new_backend_requests(ctl2, b2_after));  // a landed on b1, not b2

  // Drain holds; every client thread completes.
  release_held(ctl1, 50);
  release_held(ctl2, 50);
  cleanup.ok = true;
  for (auto& t : threads) t.join();
  wait_resolved(env, a2.digest, "b1");  // the warm binding survived the queue
}

TEST(affinity_spill_when_bound_backend_down_and_rebind) {
  MockProc b1({"--port", "0", "--slots", "2", "--control-port", "0"});
  MockProc b2({"--port", "0", "--slots", "2", "--control-port", "0"});
  REQUIRE(b1.started() && b2.started());
  ProxyEnv env;
  http::Client ctl1 = client_for(b1.control_port());
  http::Client ctl2 = client_for(b2.control_port());
  Cleanup cleanup{.mocks = {&b1, &b2}, .env = &env};
  env.add_backend("b1", b1.port(), 2, 1.0);
  env.add_backend("b2", b2.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  Agent a("agent-C");
  a.turn(c);  // completes fast (no --hold); binds to b1 (tie → lexicographic)
  wait_resolved(env, a.last_digest, "b1");
  const int64_t b1_base = state_int(ctl1, "requests_total");  // poll-counted baseline
  const int64_t b2_base = state_int(ctl2, "requests_total");

  // Bound backend goes down: next turn spills to b2 and RE-BINDS.
  env.router().on_health(env.registry().by_name("b1")->id, false, "test-down", util::now());
  a.turn(c);
  CHECK(no_new_backend_requests(ctl1, b1_base));                    // nothing new hit b1
  CHECK_EQ(state_int(ctl2, "requests_total"), b2_base + 2);         // chat + this poll
  wait_resolved(env, a.last_digest, "b2");

  // The session follows its new home even after the old backend recovers.
  env.router().on_health(env.registry().by_name("b1")->id, true, "", util::now());
  const int64_t b2_now = state_int(ctl2, "requests_total");         // baseline
  a.turn(c);
  CHECK_EQ(state_int(ctl2, "requests_total"), b2_now + 2);          // chat + this poll
  wait_resolved(env, a.last_digest, "b2");
  cleanup.ok = true;
}

TEST(affinity_cold_requests_spread) {
  MockProc b1({"--port", "0", "--slots", "4", "--control-port", "0"});
  MockProc b2({"--port", "0", "--slots", "4", "--control-port", "0"});
  REQUIRE(b1.started() && b2.started());
  ProxyEnv env;
  http::Client ctl1 = client_for(b1.control_port());
  http::Client ctl2 = client_for(b2.control_port());
  Cleanup cleanup{.mocks = {&b1, &b2}, .env = &env};
  env.add_backend("b1", b1.port(), 4, 1.0);
  env.add_backend("b2", b2.port(), 4, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  // Baselines (one poll each): requests_total = chats + polls (§2).
  const int64_t b1_base = state_int(ctl1, "requests_total");
  const int64_t b2_base = state_int(ctl2, "requests_total");
  // Three unrelated single-turn requests: equal scores resolve through the
  // warm-reservation and LRU tie-breaks, so they must not all stick to b1.
  for (const char* text : {"one", "two", "three"})
    post_json(c, "/v1/chat/completions", chat_body(text, false));
  const int64_t n1 = state_int(ctl1, "requests_total") - b1_base - 1;  // minus final poll
  const int64_t n2 = state_int(ctl2, "requests_total") - b2_base - 1;
  CHECK_EQ(n1 + n2, 3);
  CHECK(n2 >= 1);  // pure sticky-lexicographic routing would give n2 == 0
  cleanup.ok = true;
}

TEST(affinity_compaction_new_session_id) {
  MockProc mock({"--port", "0", "--slots", "2", "--echo-session", "--tokens", "1"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  const std::string full = chat_body_msgs(
      {{"system", std::string(700, 'p')},
       {"user", "first"}, {"assistant", "reply"}, {"user", "second"}});
  const auto digest_full = digest_of(full);
  const Resp r1 = post_json(c, "/v1/chat/completions", full);
  REQUIRE(r1.transport_ok);

  // Compacted rewrite: summary replaces the history → NOT a prefix-superset →
  // a different digest, a different session id, independently routed (§7.4).
  const std::string compact =
      chat_body_msgs({{"system", "summary of the above"}, {"user", "second"}});
  const auto digest_compact = digest_of(compact);
  CHECK_FALSE(digest_compact.full == digest_full.full);

  const Resp r2 = post_json(c, "/v1/chat/completions", compact);
  REQUIRE(r2.transport_ok);
  CHECK_EQ(std::string(r2.headers.get("X-LLMP-Session").value_or("")),
           core::session_id_for_digest(digest_compact));
  CHECK_EQ(std::string(r1.headers.get("X-LLMP-Session").value_or("")),
           core::session_id_for_digest(digest_full));
  cleanup.ok = true;
}

int main(int argc, char** argv) {
  resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

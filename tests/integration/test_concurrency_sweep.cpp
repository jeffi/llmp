// tests/integration — app-integration §3 test_concurrency_sweep:
// 12 clients × growing conversations against a jaguar-only topology
// (mockllama --slots 2) through the real llmp binary.
//
// Deterministic FIFO proof via control plane: every backend runs with --hold,
// so nothing completes without a release. Clients are staged one by one
// (/stats queue_depth confirms each ticket enqueued before the next send →
// ticket order == client order), then requests are released ONE at a time
// (oldest held first). After each release exactly one client completes — and
// it must be client k in order. That pins "queue drains FIFO" with zero
// timing dependence. The mockllama state file proves the backend never saw
// more than --slots concurrent requests; /stats proves zero 5xx.
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <array>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace itest;

constexpr int kClients = 12;
constexpr int kSlackMs = 8000;
// Queue budget in SECONDS, scaled by host slack (issue #1, signature B).
// Everything that paces the drain is latency()-scaled (mockllama stream
// completion, the quiesce window, the held==want gate), while a queued
// ticket's timeout is absolute wall time (llmp-spec §7.2: the wrapper fires
// expire_ticket). A fixed 30 s fuse therefore outran the drain on 2-core
// shared runners: head waiters 429'd mid-drain and the FIFO gate reported
// "next waiter never reached the backend" — starvation vs the budget, not a
// lost promote. Scaling the budget by slack keeps the §3 invariant honest:
// an admission stall still fails the held==want gate at latency(kSlackMs),
// orders of magnitude before the fuse, on any correctly-slacked host.
constexpr double kQueueTimeoutS = 30.0;

std::string filler(int i) {
  // >1024 canonical bytes per conversation so turn 2 shares turn 1's first
  // checkpoint block (same session → bound queue → still FIFO).
  std::string s = "sweep conversation " + std::to_string(i) + ": ";
  while (s.size() < 1150) s += "alpha-bravo-charlie-delta ";
  return s;
}

std::string turn_body(int i, int turn) {
  std::string body = "{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\",\"content\":\"" +
                     filler(i) + (turn >= 2 ? " turn2" : "") + "\"}";
  if (turn >= 2)
    body += ",{\"role\":\"assistant\",\"content\":\"ack " + std::to_string(i) +
            "\"},{\"role\":\"user\",\"content\":\"follow-up " + std::to_string(i) + "\"}";
  body += "],\"stream\":true}";
  return body;
}

bool saw_done(const RawConn& c) {
  return c.body().find("data: [DONE]") != std::string::npos;
}

}  // namespace

TEST(concurrency_sweep_fifo_and_cap) {
  TempPath state_file("sweep-state");
  MockProc jaguar{{"--port", "0", "--slots", "2", "--speed", "8", "--hold",
                   "--control-port", "0", "--state-file", state_file.path()}};
  REQUIRE(jaguar.started() && jaguar.port() != 0);
  auto ctrl = make_client_ptr(jaguar.control_port());
  std::unique_ptr<LmpProc> llmp;

  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "jaguar=http://127.0.0.1:" + std::to_string(jaguar.port()) + ",slots=2,speed=8",
      "--queue-timeout",   // generous → zero 5xx / zero queue-timeouts (§3)
      std::to_string(static_cast<long long>(kQueueTimeoutS * llmp::test::slack())),
      "--health-interval", "0.2",
      "--offline-probe-interval", "0.5",
      "--probe-timeout", "1",
      "--tick-interval", "0.3",
      "--status-interval", "0"};
  llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE_MSG(llmp->port() != 0, "llmp banner unparseable:\n" + llmp->log_contents());
  REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(10000)),
              "backend never came UP:\n" + llmp->log_contents());

  std::unique_ptr<llmp::http::Client> stats_c;
  const auto stats = [&] { return http_get_json(stats_client(stats_c, llmp->port()), "/stats"); };
  const auto queue_depth = [&] { return json_num(stats(), "queue_depth"); };
  const auto backend_num = [&](std::string_view field) -> int64_t {
    const Value st = stats();
    const Value* b = stats_backend(st, "jaguar");
    if (!b) return -1;
    const Value& v = b->at(std::string(field));
    return v.is_number() ? v.as_int(-1) : -1;
  };

  std::deque<RawConn> conns;  // deque: RawConn is non-movable, addresses stable
  for (size_t i = 0; i < static_cast<size_t>(kClients); ++i) conns.emplace_back();

  // ---- staged send: ticket order == client order (each send is confirmed
  // admitted/queued before the next one starts — no barging races) ----
  auto staged_round = [&](int turn) {
    for (size_t i = 0; i < static_cast<size_t>(kClients); ++i) {
      if (!conns[i].is_connected() && !conns[i].connect(llmp->port()))
        REQUIRE_MSG(false, "client connect failed");
      REQUIRE(conns[i].post("/v1/chat/completions", turn_body(static_cast<int>(i), turn)));
      if (i < 2) {  // first two are admitted onto the backend
        const int64_t want_active = static_cast<int64_t>(i) + 1;
        REQUIRE_MSG(wait_until([&] { return backend_num("active") == want_active; },
                               latency(kSlackMs)),
                    "backend admission never landed for client " + std::to_string(i));
      } else {  // ticket i must sit in the queue before client i+1 is sent
        const int64_t want_depth = static_cast<int64_t>(i) - 1;
        REQUIRE_MSG(wait_until([&] { return queue_depth() == want_depth; },
                               latency(kSlackMs)),
                    "queue never reached depth " + std::to_string(want_depth));
      }
    }
    REQUIRE_MSG(wait_until([&] { return queue_depth() == kClients - 2; },
                            latency(kSlackMs)),
                "queue never filled");
    REQUIRE_MSG(wait_until([&] { return state_int(*ctrl, "active_requests") == 2; },
                            latency(5000)),
                "both in-flight never reached the backend");
    REQUIRE_MSG(wait_until([&] { return state_int(*ctrl, "held_requests") == 2; },
                            latency(5000)),
                "both requests never parked");

    // ---- one release at a time: exactly one completion per release, and it
    // must be client k — FIFO drain pinned, control-plane driven ----
    for (size_t k = 0; k < static_cast<size_t>(kClients); ++k) {
      const Value rel = get_json(*ctrl, "/control/release?n=1");
      REQUIRE(rel.at("released").as_int(-1) == 1);
      const bool completed = wait_until(
          [&] {
            for (auto& c : conns) c.pump(std::chrono::milliseconds(0));
            return saw_done(conns[k]);
          },
          latency(kSlackMs));
      REQUIRE_MSG(completed, "client " + std::to_string(k) + " never completed");
      // Nobody else may have completed: strict FIFO, no barging. ONE shared
      // latency(100) quiesce window scanned across every conn — a per-conn
      // window serialized 11× it per release (24 releases → minutes of pure
      // waiting on constrained runners, and a legitimate drain then risks
      // the ctest hang cap). The assert is unchanged: anything completing
      // inside the window is caught by the scan in flight when its bytes
      // arrive (pump returns immediately on readable, polls only to bound).
      const auto quiet_until = std::chrono::steady_clock::now() + latency(100);
      for (size_t j = 0; j < static_cast<size_t>(kClients); ++j) {
        if (j == k) continue;
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            quiet_until - std::chrono::steady_clock::now());
        conns[j].pump(left.count() > 0 ? left : std::chrono::milliseconds(0));
        if (saw_done(conns[j]))
          REQUIRE_MSG(false, "client " + std::to_string(j) +
                                 " completed out of order (before release #" +
                                 std::to_string(j + 1) + ")");
      }
      CHECK_EQ(conns[k].status(), 200);
      CHECK_TRUE(conns[k].body().find("tok0") != std::string::npos);  // deterministic text
      CHECK_TRUE(conns[k].await_complete(latency(2000)));  // drain framing before reuse
      conns[k].next_response();
      const int remaining = kClients - static_cast<int>(k) - 1;
      if (remaining > 0) {  // next head of queue must be admitted + parked
        const int64_t want = remaining >= 2 ? 2 : 1;
        // Failure-report triage (issue #1): a queued client that already
        // holds a 429 llmp_queue_timeout means the QUEUE BUDGET was outrun
        // (ticket expired before its turn), NOT a lost promote — the scan
        // is conclusive because saw_done's wait_until drained every conn on
        // every poll and an expired ticket answers within one slice of its
        // fuse, i.e. long before this gate's latency(kSlackMs) window ends.
        const auto expiry_hint = [&conns] {
          for (auto& c : conns) {
            c.pump(std::chrono::milliseconds(0));
            if (c.status() == 429)
              return std::string(" (a queued client already received 429"
                                 " llmp_queue_timeout: ticket expired —"
                                 " queue budget outrun, not a lost wake-up)");
          }
          return std::string();
        };
        REQUIRE_MSG(wait_until(
                        [&] {
                          return state_int(*ctrl, "held_requests") == want &&
                                 state_int(*ctrl, "active_requests") == want;
                        },
                        latency(kSlackMs)),
                    "next waiter never reached the backend after release " +
                        std::to_string(k) + expiry_hint());
      }
    }
  };

  staged_round(1);  // twelve conversations

  // Round 2: the same twelve conversations grow (turn 2 shares turn 1's
  // checkpoint → same session, bound queue — still strict FIFO).
  staged_round(2);

  // ---- quiesce: queue empty, no 5xx anywhere ----
  CHECK_TRUE(wait_until([&] { return queue_depth() == 0; }, latency(kSlackMs)));
  {
    const Value st = stats();
    CHECK_EQ(json_num(st, "queue_depth"), 0);
    const Value& recent = st.at("recent");
    CHECK_TRUE(recent.is_array());
    CHECK_TRUE(recent.size() >= static_cast<size_t>(2 * kClients));
    for (const Value& r : recent.elems()) {
      const int64_t code = r.at("status").as_int(0);
      CHECK_TRUE(code < 500);  // no 5xx other than configured timeouts — none
    }
  }

  // ---- graceful mock stop → state file: never more than --slots concurrent ----
  const int mock_exit = jaguar.terminate(10000);
  CHECK_EQ(mock_exit, 0);
  {
    std::ifstream in(state_file.path(), std::ios::binary);
    REQUIRE(in.good());
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    const auto parsed = llmp::json::parse(text);
    const auto* v = std::get_if<llmp::json::Value>(&parsed);
    REQUIRE(v != nullptr);
    CHECK_TRUE(v->at("max_concurrent_requests").as_int(99) <= 2);  // slots=2 cap
    CHECK_EQ(v->at("erase_count").as_int(-1), 0);
  }

  // ---- graceful llmp stop, nothing in flight → exit 0 (§9) ----
  CHECK_EQ(llmp->terminate(30000), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

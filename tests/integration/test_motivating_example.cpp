// tests/integration — THE acceptance test for the product thesis
// (app-integration §3): the llmp-spec §7.1 jaguar/taddy trace replayed over
// the wire against the real llmp binary + three mockllama subprocesses.
//
// Pinned choreography: every backend runs with --hold, so a request stays
// in-flight (head relayed, body parked) until a control-plane release. Agents
// A–E are raw-socket conversations scripted step by step on ONE thread; every
// state transition is awaited through /stats or mockllama /control/state
// polling — completions and placements are control-driven, never timing luck.
// Variant 2 pins the §7.1 mechanism note (D released early → E lands jaguar).
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <memory>
#include <string>

namespace {

using namespace itest;

constexpr int kSlackMs = 8000;  // generous wait ceiling; determinism via polling

struct Topology {
  MockProc jaguar{{"--port", "0", "--slots", "2", "--speed", "2", "--hold",
                   "--control-port", "0"}};
  MockProc taddy1{{"--port", "0", "--slots", "1", "--speed", "1", "--hold",
                   "--control-port", "0"}};
  MockProc taddy2{{"--port", "0", "--slots", "1", "--speed", "1", "--hold",
                   "--control-port", "0"}};
  std::unique_ptr<LmpProc> llmp;
  std::unique_ptr<llmp::http::Client> ctrl_jaguar;
  std::unique_ptr<llmp::http::Client> ctrl_t1;
  std::unique_ptr<llmp::http::Client> ctrl_t2;
  std::unique_ptr<llmp::http::Client> stats_c;

  Topology() {
    REQUIRE(jaguar.started() && jaguar.port() != 0);
    REQUIRE(taddy1.started() && taddy1.port() != 0);
    REQUIRE(taddy2.started() && taddy2.port() != 0);
    const std::vector<std::string> args{
        "--port", "0",
        "--backend",
        "jaguar=http://127.0.0.1:" + std::to_string(jaguar.port()) + ",slots=2,speed=2",
        "--backend",
        "taddy-1=http://127.0.0.1:" + std::to_string(taddy1.port()) + ",slots=1,speed=1",
        "--backend",
        "taddy-2=http://127.0.0.1:" + std::to_string(taddy2.port()) + ",slots=1,speed=1",
        "--session-ttl", "30",       // §3 accelerated config
        "--cache-reserve", "30",
        "--queue-timeout", "5",
        "--health-interval", "0.2",  // accelerated: UP states exist fast
        "--offline-probe-interval", "0.5",
        "--probe-timeout", "1",
        "--tick-interval", "0.2",
        "--status-interval", "0"};
    llmp = std::make_unique<LmpProc>(args);
    REQUIRE(llmp->started());
    REQUIRE_MSG(llmp->port() != 0, "llmp banner unparseable:\n" + llmp->log_contents());
    ctrl_jaguar = make_client_ptr(jaguar.control_port());
    ctrl_t1 = make_client_ptr(taddy1.control_port());
    ctrl_t2 = make_client_ptr(taddy2.control_port());
    // Probe every backend UP before starting traffic (§7.4: Unknown never routes).
    REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(10000)),
                "backends never came UP:\n" + llmp->log_contents());
  }

  Value stats() { return http_get_json(stats_client(stats_c, llmp->port()), "/stats"); }

  int64_t backend_stat(const std::string& name, std::string_view field) {
    const Value st = stats();  // keep the document alive: stats_backend points into it
    const Value* b = stats_backend(st, name);
    if (!b) return -1;
    const Value& v = b->at(std::string(field));
    if (v.is_bool()) return v.as_bool() ? 1 : 0;
    return v.is_number() ? v.as_int(-1) : -1;
  }

  std::string warm_holder(const std::string& name) {
    const Value st = stats();
    const Value* b = stats_backend(st, name);
    return b ? std::string(b->at("warm_holder").as_string("")) : std::string("<missing>");
  }

  bool wait_backend_active(const std::string& name, int64_t want) {
    return wait_until([&] { return backend_stat(name, "active") == want; },
                      latency(kSlackMs));
  }
};

// One scripted agent: send, await the live-relayed head, capture placement.
struct Agent {
  RawConn conn;
  int status = 0;
  std::string backend;

  void start(uint16_t port, const std::string& body) {
    REQUIRE(conn.connect(port));
    REQUIRE(conn.post("/v1/chat/completions", body));
    REQUIRE_MSG(conn.await_head(latency(kSlackMs)), "no head from llmp");
    status = conn.status();
    backend = conn.header("X-LLMP-Backend");
  }
};

void finish_agent(Agent& a) {
  const bool done = a.conn.await_body(
      [](const std::string& b) { return b.find("data: [DONE]") != std::string::npos; },
      latency(kSlackMs));
  REQUIRE_MSG(done, "stream never completed");
}

void release_and_finish(llmp::http::Client& ctrl, Agent& a) {
  release_held(ctrl, 1);
  finish_agent(a);
}

std::string conv(std::string_view who) {
  return chat_body("motivating conversation " + std::string(who), true);
}

}  // namespace

// Steps 1–8 of llmp-spec §7.1, pinned choreography: B's continuation stays in
// flight through step 8, D stays in flight, E wins taddy-2 on fewer-active.
TEST(motivating_example_trace_8_steps) {
  Topology t;

  // ---- step 1: A (new) → jaguar (speed 2.0 beats 1.0); jaguar warm = A ----
  Agent A;
  A.start(t.llmp->port(), conv("A"));
  CHECK_EQ(A.status, 200);
  CHECK_EQ(A.backend, std::string("jaguar"));
  CHECK_TRUE(t.wait_backend_active("jaguar", 1));
  const std::string wA = t.warm_holder("jaguar");
  CHECK_TRUE(!wA.empty());
  CHECK_EQ(state_int(*t.ctrl_jaguar, "active_requests"), 1);
  CHECK_EQ(state_int(*t.ctrl_jaguar, "held_requests"), 1);
  CHECK_EQ(t.warm_holder("taddy-2"), std::string(""));  // never used

  // ---- step 2: B (new) → taddy-1: jaguar 1.0×0.25 (warm A) vs taddies 1.0;
  //      tie: equal active → equal last_used → lexicographic → taddy-1
  Agent B1;
  B1.start(t.llmp->port(), conv("B"));
  CHECK_EQ(B1.backend, std::string("taddy-1"));
  CHECK_TRUE(t.wait_backend_active("taddy-1", 1));
  const std::string wB = t.warm_holder("taddy-1");
  CHECK_TRUE(!wB.empty() && wB != wA);
  CHECK_EQ(t.warm_holder("jaguar"), wA);  // unchanged

  // ---- step 3: A finishes → jaguar released; warm refreshed to A (window
  //      restarts — proven by step 4's scoring)
  release_and_finish(*t.ctrl_jaguar, A);
  CHECK_TRUE(t.wait_backend_active("jaguar", 0));
  CHECK_EQ(t.warm_holder("jaguar"), wA);

  // ---- step 4: C (new) → taddy-2: jaguar idle but warm(A) 2.0×0.25 = 0.5;
  //      taddy-1 full; taddy-2 never-warm → 1.0
  Agent C;
  C.start(t.llmp->port(), conv("C"));
  CHECK_EQ(C.backend, std::string("taddy-2"));
  CHECK_TRUE(t.wait_backend_active("taddy-2", 1));

  // ---- step 5: D (new) → jaguar: both taddies full (active == slots);
  //      jaguar warm_holder flips to D
  Agent D;
  D.start(t.llmp->port(), conv("D"));
  CHECK_EQ(D.backend, std::string("jaguar"));
  CHECK_TRUE(t.wait_backend_active("jaguar", 1));
  const std::string wD = t.warm_holder("jaguar");
  CHECK_TRUE(!wD.empty() && wD != wA);
  CHECK_EQ(state_int(*t.ctrl_jaguar, "active_requests"), 1);  // D held
  CHECK_EQ(state_int(*t.ctrl_t1, "held_requests"), 1);        // B1 held
  CHECK_EQ(state_int(*t.ctrl_t2, "held_requests"), 1);        // C held

  // ---- step 6: B1 and C finish → warm taddy-1=B, taddy-2=C (release refresh)
  release_and_finish(*t.ctrl_t1, B1);
  release_and_finish(*t.ctrl_t2, C);
  CHECK_TRUE(t.wait_backend_active("taddy-1", 0));
  CHECK_TRUE(t.wait_backend_active("taddy-2", 0));
  const std::string wC = t.warm_holder("taddy-2");
  CHECK_EQ(t.warm_holder("taddy-1"), wB);
  CHECK_TRUE(!wC.empty() && wC != wB);  // distinct conversations → distinct ids

  // ---- step 7: B returns (binding hit within --session-ttl) → taddy-1;
  //      this continuation stays in flight through step 8
  Agent B2;
  B2.start(t.llmp->port(), conv("B"));
  CHECK_EQ(B2.backend, std::string("taddy-1"));
  CHECK_TRUE(t.wait_backend_active("taddy-1", 1));
  CHECK_EQ(state_int(*t.ctrl_t1, "active_requests"), 1);

  // ---- step 8: E (new): jaguar active(D)=1 → 2.0/2 × 0.25 = 0.25; taddy-1
  //      full; taddy-2 active=0 warm(C, in window) → 0.25;
  //      tie → FEWER ACTIVE → taddy-2 ✓
  Agent E;
  E.start(t.llmp->port(), conv("E"));
  CHECK_EQ(E.backend, std::string("taddy-2"));
  CHECK_TRUE(t.wait_backend_active("taddy-2", 1));
  CHECK_EQ(state_int(*t.ctrl_t2, "active_requests"), 1);      // E held
  CHECK_EQ(state_int(*t.ctrl_t1, "active_requests"), 1);      // B through step 8
  CHECK_EQ(state_int(*t.ctrl_jaguar, "active_requests"), 1);  // D in flight

  // Drain everything via control-plane releases (no timing dependence).
  release_and_finish(*t.ctrl_jaguar, D);
  release_and_finish(*t.ctrl_t1, B2);
  release_and_finish(*t.ctrl_t2, E);
  CHECK_EQ(E.status, 200);
}

// §7.1 mechanism note, integration variant: with D already finished, jaguar
// scores 2.0 idle × warm(D) 0.25 = 0.5 vs taddy-2's warm(C) 1.0 × 0.25 = 0.25
// → E lands jaguar. Same pinned choreography through step 7.
TEST(motivating_example_mechanism_note_D_finished_gives_E_jaguar) {
  Topology t;

  Agent A;
  A.start(t.llmp->port(), conv("A"));
  CHECK_EQ(A.backend, std::string("jaguar"));
  CHECK_TRUE(t.wait_backend_active("jaguar", 1));

  Agent B1;
  B1.start(t.llmp->port(), conv("B"));
  CHECK_EQ(B1.backend, std::string("taddy-1"));
  CHECK_TRUE(t.wait_backend_active("taddy-1", 1));

  release_and_finish(*t.ctrl_jaguar, A);
  CHECK_TRUE(t.wait_backend_active("jaguar", 0));

  Agent C;
  C.start(t.llmp->port(), conv("C"));
  CHECK_EQ(C.backend, std::string("taddy-2"));
  CHECK_TRUE(t.wait_backend_active("taddy-2", 1));

  Agent D;
  D.start(t.llmp->port(), conv("D"));
  CHECK_EQ(D.backend, std::string("jaguar"));
  CHECK_TRUE(t.wait_backend_active("jaguar", 1));

  release_and_finish(*t.ctrl_t1, B1);
  release_and_finish(*t.ctrl_t2, C);
  CHECK_TRUE(t.wait_backend_active("taddy-1", 0));
  CHECK_TRUE(t.wait_backend_active("taddy-2", 0));

  Agent B2;
  B2.start(t.llmp->port(), conv("B"));
  CHECK_EQ(B2.backend, std::string("taddy-1"));
  CHECK_TRUE(t.wait_backend_active("taddy-1", 1));

  // THE variant: D releases BEFORE E arrives → jaguar idle, warm(D).
  release_and_finish(*t.ctrl_jaguar, D);
  CHECK_TRUE(t.wait_backend_active("jaguar", 0));

  Agent E;
  E.start(t.llmp->port(), conv("E"));
  CHECK_EQ(E.backend, std::string("jaguar"));  // 0.5 > 0.25
  CHECK_TRUE(t.wait_backend_active("jaguar", 1));
  CHECK_EQ(state_int(*t.ctrl_t1, "active_requests"), 1);  // B still in flight

  release_and_finish(*t.ctrl_jaguar, E);
  release_and_finish(*t.ctrl_t1, B2);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

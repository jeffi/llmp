// tests/integration — app-integration §3 test_backend_offline_cycle
// (llmp-spec §7.3/§7.4): 3 equal-speed backends carry three warm
// conversations; mockllama #2 ("bravo", fixed port) is SIGKILLed mid-life.
//
// Pinned:
//   * console DOWN line ≤ latency(1500) of the kill — FAILURE-DRIVEN via an
//     in-flight request: bravo's bound conversation continues immediately
//     after the kill, its forward dies before the response head (§7.3), and
//     that attempt marks bravo Unhealthy on the spot. llmp runs with
//     --health-interval 10 so a probe CANNOT be the cause inside the
//     asserted window (the DOWN line measurably arrives with the retried
//     request, ~ms after the kill, not on the 10 s poll cycle);
//   * the failed bound request RE-ADMITTS on a survivor (retry excludes
//     bravo) → the client still sees 200; traffic routes around bravo while
//     it is Unhealthy; conversations bound to alpha/charlie keep landing on
//     their backends (unaffected);
//   * its affinity bindings vanish: bindings_view entries for bravo drop to
//     0 and its warm_holder clears (no warm penalty retained for a dead
//     cache, §7.4);
//   * restart on the SAME port → UP line ≤ latency(2000) at the accelerated
//     --offline-probe-interval 1, rejoined as a COLD candidate (warm_holder
//     empty; at equal speed a FRESH conversation picks it over the warm-
//     penalized survivors, while the pre-kill conversation follows its
//     re-established binding on the survivor — it does NOT land on the
//     rejoiner);
//   * probe cadence: the TWO SURVIVING backends' health_probe_count (from
//     their own /control/state) keeps the healthy 10 s cadence across the
//     whole ≥2-interval observation window (bounds: window/interval − 1 …
//     window/interval + 2). The DEAD backend's probe count is unobservable
//     (it is dead — honest resolution per the M5a brief): its re-probe
//     cadence is pinned behaviorally instead — the restart answers an
//     offline probe within ≤ latency(2000) ≈ one 1 s offline interval.
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace itest;

std::string filler(int i) {
  std::string s = "offline-cycle conversation " + std::to_string(i) + ": ";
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

// One streamed chat to completion; returns the X-LLMP-Backend header.
std::string serve_chat(uint16_t port, const std::string& body) {
  RawConn c;
  if (!c.connect(port)) return "<connect-failed>";
  if (!c.post("/v1/chat/completions", body)) return "<post-failed>";
  if (!c.await_complete(std::chrono::milliseconds(llmp::test::latency(30000).count())))
    return "<no-response>";
  return c.header("X-LLMP-Backend");
}

size_t count_bindings(const Value& stats_root, std::string_view backend) {
  size_t n = 0;
  const Value& arr = stats_root.at("bindings_view");
  if (!arr.is_array()) return 0;
  for (const Value& b : arr.elems())
    if (b.at("backend").as_string("") == backend) ++n;
  return n;
}

}  // namespace

TEST(backend_offline_cycle) {
  const int bravo_port = llmp::test::LoopbackPort();
  REQUIRE(bravo_port > 0);
  MockProc alpha{{"--port", "0", "--slots", "1", "--speed", "2", "--tokens", "6",
                  "--control-port", "0"}};
  MockProc bravo{{"--port", std::to_string(bravo_port), "--slots", "1", "--speed", "2",
                  "--tokens", "6"}};
  MockProc charlie{{"--port", "0", "--slots", "1", "--speed", "2", "--tokens", "6",
                    "--control-port", "0"}};
  REQUIRE(alpha.started() && bravo.started() && charlie.started());
  REQUIRE_MSG(bravo.port() == static_cast<uint16_t>(bravo_port),
              "bravo lost its fixed port");
  const std::unique_ptr<llmp::http::Client> alpha_ctrl =
      make_client_ptr(alpha.control_port());
  const std::unique_ptr<llmp::http::Client> charlie_ctrl =
      make_client_ptr(charlie.control_port());

  // --health-interval 10: healthy probes are RARE, so any DOWN inside the
  // asserted window is request-path-driven (§7.3), not a poll result.
  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "alpha=http://127.0.0.1:" + std::to_string(alpha.port()) + ",slots=1,speed=2",
      "--backend",
      "bravo=http://127.0.0.1:" + std::to_string(bravo.port()) + ",slots=1,speed=2",
      "--backend",
      "charlie=http://127.0.0.1:" + std::to_string(charlie.port()) + ",slots=1,speed=2",
      "--health-interval", "10",
      "--offline-probe-interval", "1",
      "--probe-timeout", "1",
      "--queue-timeout", "30",
      "--cache-reserve", "300",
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

  // Three warm conversations, one per backend — equal speeds resolve the tie
  // by fewer-active → LRU → name, so staging order pins alpha → bravo →
  // charlie (same mechanism test_failure_topology pins).
  CHECK_EQ(serve_chat(llmp->port(), chat(1, false)), std::string("alpha"));
  CHECK_EQ(serve_chat(llmp->port(), chat(2, false)), std::string("bravo"));
  CHECK_EQ(serve_chat(llmp->port(), chat(3, false)), std::string("charlie"));
  REQUIRE_MSG(wait_until([&] { return count_bindings(stats(), "bravo") >= 1; },
                          latency(5000)),
              "bravo never gained a binding:\n" + llmp->log_contents());

  // Cadence baseline for the SURVIVORS (their own control planes).
  const auto t_cad0 = std::chrono::steady_clock::now();
  const int64_t a0 = state_int(*alpha_ctrl, "health_probe_count");
  const int64_t c0 = state_int(*charlie_ctrl, "health_probe_count");

  // ---- kill bravo; bravo's bound conversation continues immediately: the
  // forward hits the dead pooled connection BEFORE the head → §7.3 marks
  // bravo Unhealthy on the spot and retries with bravo excluded.
  const auto t_kill = std::chrono::steady_clock::now();
  bravo.kill_now();
  RawConn r4;
  REQUIRE_MSG(r4.connect(llmp->port()), "client connect failed");
  REQUIRE(r4.post("/v1/chat/completions", chat(2, true)));

  // DOWN line ≤ 1 s (slack-scaled) — failure-driven, NOT a 10 s poll result.
  // Measured while the retried attempt is still streaming.
  CHECK_TRUE(wait_until(
      [&] { return llmp->log_contents().find("backend bravo DOWN") != std::string::npos; },
      latency(1500)));
  const long long down_ms = static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t_kill)
          .count());
  CHECK_TRUE(down_ms <= latency(1500).count());

  CHECK_TRUE(r4.await_complete(latency(15000)));  // retried → served, not 5xx
  CHECK_EQ(r4.status(), 200);
  const std::string surv = r4.header("X-LLMP-Backend");
  CHECK_TRUE(surv == "alpha" || surv == "charlie");  // never bravo

  CHECK_TRUE(backend_int("bravo", "healthy") == 0);
  {
    const Value st = stats();
    const Value* b = stats_backend(st, "bravo");
    REQUIRE(b != nullptr);
    CHECK_TRUE(!std::string(b->at("last_error").as_string()).empty());
  }
  {
    const std::string log = llmp->log_contents();
    const size_t at = log.find("backend bravo DOWN");
    CHECK_TRUE(at != std::string::npos);
    CHECK_TRUE(log.find('(', at) < log.find('\n', at));  // DOWN (detail)
  }

  // §7.4: bravo's bindings died with its caches, warm penalty cleared.
  REQUIRE_MSG(
      wait_until(
          [&] {
            const Value st = stats();
            const Value* b = stats_backend(st, "bravo");
            return b && count_bindings(st, "bravo") == 0 &&
                   std::string(b->at("warm_holder").as_string()).empty();
          },
          latency(5000)),
      "bravo kept bindings/warm state:\n" + llmp::json::dump(stats()) +
          "\n" + llmp->log_contents());

  // Fresh traffic avoids bravo; survivors' conversations are unaffected.
  {
    const std::string b = serve_chat(llmp->port(), chat(4, false));
    CHECK_TRUE(b == "alpha" || b == "charlie");
  }
  CHECK_EQ(serve_chat(llmp->port(), chat(1, true)), std::string("alpha"));  // warm hit

  // ---- restart on the SAME port → UP at the 1 s offline cadence (≤ 2 s).
  const auto t_restart = std::chrono::steady_clock::now();
  MockProc bravo2{{"--port", std::to_string(bravo_port), "--slots", "1", "--speed", "2",
                   "--tokens", "6"}};
  REQUIRE_MSG(bravo2.started() && bravo2.port() == static_cast<uint16_t>(bravo_port),
              "bravo restart on the same port failed");
  CHECK_TRUE(wait_until(
      [&] { return llmp->log_contents().find("backend bravo UP") != std::string::npos; },
      latency(2000)));
  const long long up_ms = static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t_restart)
          .count());
  CHECK_TRUE(up_ms <= latency(2000).count());
  REQUIRE_MSG(wait_until([&] { return backend_int("bravo", "healthy") == 1; },
                          latency(5000)),
              "bravo never rejoined Healthy:\n" + llmp->log_contents());

  // Cold rejoin (§7.4): no warm reservation → at equal speed a FRESH
  // conversation prefers the cold rejoiner over the warm-penalized
  // survivors…
  {
    const Value st = stats();
    const Value* b = stats_backend(st, "bravo");
    REQUIRE(b != nullptr);
    CHECK_TRUE(std::string(b->at("warm_holder").as_string()).empty());  // cold
  }
  CHECK_EQ(serve_chat(llmp->port(), chat(5, false)), std::string("bravo"));
  // …while the pre-kill conversation follows its re-established binding on
  // the survivor — it does NOT land on the cold rejoiner.
  CHECK_EQ(serve_chat(llmp->port(), chat(2, true)), surv);

  // ---- survivors kept the healthy 10 s cadence across ≥2 intervals,
  // including the whole down/rejoin cycle (nothing stalled them). Close the
  // window FIRST, then measure the window and the deltas over the same span.
  REQUIRE_MSG(wait_until(
                  [&] {
                    const auto w = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - t_cad0)
                                       .count();
                    return w >= 23000;  // ≥ 2 healthy intervals + margin
                  },
                  latency(15000)),
              "cadence observation window never closed");
  const long long win_ms = static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t_cad0)
          .count());
  const int64_t da = state_int(*alpha_ctrl, "health_probe_count") - a0;
  const int64_t dc = state_int(*charlie_ctrl, "health_probe_count") - c0;
  CHECK_TRUE(da >= win_ms / 10000 - 1);  // never slower than the healthy cadence
  CHECK_TRUE(dc >= win_ms / 10000 - 1);  //   by more than one probe
  CHECK_TRUE(da <= win_ms / 10000 + 2);  // never faster (no probe storm)
  CHECK_TRUE(dc <= win_ms / 10000 + 2);

  CHECK_EQ(llmp->terminate(), 0);
  CHECK_EQ(bravo2.terminate(), 0);
  CHECK_EQ(alpha.terminate(), 0);
  CHECK_EQ(charlie.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

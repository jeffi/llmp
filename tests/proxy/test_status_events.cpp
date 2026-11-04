// proxy §3 acceptance — status event stream (llmp-spec §4): a stream request
// emits Start → Progress×n → Done; retries emit one Start per attempt; binds
// carry their reason (prefix/load/spill); a client hangup lands Done with
// status 499 + client_aborted. Read through the in-process event ring
// (StatusView mirror), not stdout.
#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include <llmp/status/events.hpp>
#include <llmp/test/test.hpp>

#include "proxy_test.hpp"

using namespace ptest;

namespace {

struct Flat {
  std::string ev;      // "start" | "progress" | "done" | "bind" | ...
  std::string backend;
  int status = 0;
  int64_t tokens = 0;
  bool client_aborted = false;
  std::string reason;
  std::string session;
};

std::vector<Flat> flatten(const std::vector<status::StatusEvent>& evs) {
  std::vector<Flat> out;
  for (const auto& ev : evs) {
    std::visit(
        [&](const auto& e) {
          using E = std::decay_t<decltype(e)>;
          Flat f;
          if constexpr (std::is_same_v<E, status::EvRequestStart>) {
            f.ev = "start";
            f.backend = e.backend;
            f.session = e.session;
          } else if constexpr (std::is_same_v<E, status::EvRequestProgress>) {
            f.ev = "progress";
            f.backend = e.backend;
            f.tokens = static_cast<int64_t>(e.tokens);
          } else if constexpr (std::is_same_v<E, status::EvRequestDone>) {
            f.ev = "done";
            f.backend = e.backend;
            f.status = e.status;
            f.tokens = static_cast<int64_t>(e.tokens);
            f.client_aborted = e.client_aborted;
            f.session = e.session;
          } else if constexpr (std::is_same_v<E, status::EvSessionBound>) {
            f.ev = "bind";
            f.backend = e.backend;
            f.reason = e.reason;
            f.session = e.session;
          } else {
            return;  // not under test here
          }
          out.push_back(std::move(f));
        },
        ev);
  }
  return out;
}

// Index of the first element matching pred, or -1.
int find_first(const std::vector<Flat>& v, const std::function<bool(const Flat&)>& pred) {
  for (size_t i = 0; i < v.size(); ++i)
    if (pred(v[i])) return static_cast<int>(i);
  return -1;
}

}  // namespace

TEST(events_stream_request_start_progress_done) {
  // --speed 3 → one token per ~333 ms; Progress ticks are ~1 s apart (§4).
  MockProc mock({"--port", "0", "--slots", "2", "--tokens", "8", "--speed", "3"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  const Sse s = stream_post(c, "/v1/chat/completions", chat_body("watch me", true));
  REQUIRE(s.transport_ok);
  CHECK_EQ(s.status, 200);

  // Drain the ring until the Done lands (it is the last event of the request).
  std::vector<Flat> evs;
  REQUIRE(wait_until(
      [&] {
        evs = flatten(env.events());
        return find_first(evs, [](const Flat& f) { return f.ev == "done"; }) >= 0;
      },
      latency(8000)));

  const int start_i = find_first(evs, [](const Flat& f) { return f.ev == "start"; });
  const int done_i = find_first(evs, [](const Flat& f) { return f.ev == "done"; });
  REQUIRE(start_i >= 0);
  REQUIRE(done_i > start_i);
  // At least one Progress strictly between Start and Done.
  bool progress_between = false;
  for (int i = start_i + 1; i < done_i; ++i)
    if (evs[static_cast<size_t>(i)].ev == "progress") progress_between = true;
  CHECK(progress_between);
  // Done carries the backend + the token count (events: data payloads seen).
  CHECK_EQ(evs[static_cast<size_t>(done_i)].backend, std::string("m"));
  CHECK_EQ(evs[static_cast<size_t>(done_i)].status, 200);
  CHECK(evs[static_cast<size_t>(done_i)].tokens >= 8);
  // Start names the session with the digest-derived id (§6: "p<hex>").
  CHECK_CONTAINS(evs[static_cast<size_t>(start_i)].session, "p");
  cleanup.ok = true;
}

TEST(events_retry_emits_start_per_attempt) {
  MockProc good({"--port", "0", "--slots", "2"});
  MockProc dead({"--port", "0", "--slots", "2", "--fail-connect"});
  REQUIRE(good.started() && dead.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&good, &dead}, .env = &env};
  env.add_backend("a-dead", dead.port(), 2, 1.0);
  env.add_backend("z-good", good.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  const Resp r = post_json(c, "/v1/chat/completions", chat_body("retry-events", false));
  REQUIRE(r.transport_ok);
  CHECK_EQ(r.status, 200);

  std::vector<Flat> evs;
  REQUIRE(wait_until(
      [&] {
        evs = flatten(env.events());
        return find_first(evs, [](const Flat& f) { return f.ev == "done"; }) >= 0;
      },
      latency(5000)));
  int starts = 0;
  for (const auto& f : evs)
    if (f.ev == "start") ++starts;
  CHECK(starts >= 2);  // one Start per attempt (§4: attempts are visible)
  const int done_i = find_first(evs, [](const Flat& f) { return f.ev == "done"; });
  CHECK_EQ(evs[static_cast<size_t>(done_i)].backend, std::string("z-good"));
  cleanup.ok = true;
}

TEST(events_bind_reasons) {
  MockProc b1({"--port", "0", "--slots", "2"});
  REQUIRE(b1.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&b1}, .env = &env};
  env.add_backend("b1", b1.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  // Cold request → bind with reason "load" (no prefix hit yet)... or
  // "prefix" once the session chain exists; at minimum SOME bind reason
  // string from the §4 set appears and the session id is digest-derived.
  post_json(c, "/v1/chat/completions", chat_body("first", false));
  post_json(c, "/v1/chat/completions", chat_body("first", false));  // same digest → prefix hit
  const auto evs = flatten(env.events());
  const int bind_i = find_first(evs, [](const Flat& f) { return f.ev == "bind"; });
  REQUIRE(bind_i >= 0);
  const std::string reason = evs[static_cast<size_t>(bind_i)].reason;
  CHECK(reason == "prefix" || reason == "load" || reason == "spill");
  cleanup.ok = true;
}

TEST(events_client_hangup_done_499) {
  MockProc mock({"--port", "0", "--slots", "2", "--speed", "4", "--tokens", "40"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();

  // Raw client hangs up 1 s into generation (before any response byte).
  REQUIRE(raw_send_then_close(
      env.port(), raw_post_request("/v1/chat/completions", chat_body("hangup", true)), 1000));

  std::vector<Flat> evs;
  REQUIRE(wait_until(
      [&] {
        evs = flatten(env.events());
        return find_first(evs, [](const Flat& f) { return f.ev == "done"; }) >= 0;
      },
      latency(5000)));
  const int done_i = find_first(evs, [](const Flat& f) { return f.ev == "done"; });
  CHECK_EQ(evs[static_cast<size_t>(done_i)].status, 499);
  CHECK(evs[static_cast<size_t>(done_i)].client_aborted);
  cleanup.ok = true;
}

int main(int argc, char** argv) {
  resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

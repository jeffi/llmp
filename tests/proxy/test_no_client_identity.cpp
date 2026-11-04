// proxy §3 acceptance — no client-declared identity (llmp-spec §6.4): a
// client-sent X-LLMP-Session REQUEST header is ignored for routing; the header
// llmp forwards toward the backend carries the COMPUTED (digest-derived) id,
// which mockllama --echo-session surfaces on the response head.
#include <string>
#include <vector>

#include <llmp/core/digest.hpp>
#include <llmp/json/json.hpp>
#include <llmp/test/test.hpp>

#include "proxy_test.hpp"

using namespace ptest;

namespace {

// Recompute the expected session id for a body exactly as the pipeline does
// (digest → session_id_for_digest) — the golden for the echoed header.
std::string expected_session(std::string_view body_text) {
  auto p = json::parse(body_text);
  const auto* v = std::get_if<json::Value>(&p);
  if (!v) return "<unparseable>";
  const core::PromptDigest d = core::make_digest(*v, 1024);
  return core::session_id_for_digest(d);
}

std::string echoed_session(const Resp& r) {
  return std::string(r.headers.get("X-LLMP-Session").value_or(""));
}

}  // namespace

TEST(client_sent_session_header_ignored) {
  MockProc mock({"--port", "0", "--slots", "1", "--echo-session", "--tokens", "2"});
  REQUIRE_MSG(mock.started() && mock.port() > 0, "mockllama did not start");
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 1, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  const std::string body = chat_body("identity probe", false);

  http::Headers spoof;
  spoof.add("X-LLMP-Session", "client-declared-123");
  const Resp r = post_json(c, "/v1/chat/completions", body, spoof);
  REQUIRE(r.transport_ok);
  CHECK_EQ(r.status, 200);

  // The backend saw the COMPUTED id — not the client-declared one (§6.4).
  const std::string seen = echoed_session(r);
  CHECK_FALSE(seen == "client-declared-123");
  CHECK_EQ(seen, expected_session(body));
  CHECK(seen.size() > 1 && seen[0] == 'p');  // "p<full.a hex>" shape

  // A second, DIFFERENT conversation carrying the SAME spoofed header must
  // get its own distinct computed id (no collapse onto one session).
  const std::string body2 = chat_body("different conversation", false);
  http::Headers spoof2;
  spoof2.add("X-LLMP-Session", "client-declared-123");
  const Resp r2 = post_json(c, "/v1/chat/completions", body2, spoof2);
  REQUIRE(r2.transport_ok);
  const std::string seen2 = echoed_session(r2);
  CHECK_EQ(seen2, expected_session(body2));
  CHECK_FALSE(seen2 == seen);
  cleanup.ok = true;
}

TEST(identity_rebinding_on_growing_prefix) {
  // Digest-derived identity means the FORWARDED id recomputes per body (the
  // header is debug-only, §6.4) — while ROUTING identity comes from the
  // digest CHAIN: every turn of a growing conversation resolves back to the
  // session bound at turn 1 (prefix affinity, §6.3). Client headers never
  // influence either.
  MockProc mock({"--port", "0", "--slots", "2", "--echo-session", "--tokens", "1"});
  REQUIRE_MSG(mock.started() && mock.port() > 0, "mockllama did not start");
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  std::vector<std::pair<std::string, std::string>> msgs = {{"user", std::string(1500, 'a')}};
  std::string bound_session;
  for (int turn = 0; turn < 3; ++turn) {
    const std::string body = chat_body_msgs(msgs, false);
    http::Headers spoof;
    spoof.add("X-LLMP-Session", "client-declared-" + std::to_string(turn));  // ignored
    const Resp r = post_json(c, "/v1/chat/completions", body, spoof);
    REQUIRE(r.transport_ok);
    auto p = json::parse(body);
    REQUIRE(std::holds_alternative<json::Value>(p));
    const auto d = core::make_digest(std::get<json::Value>(p), 1024);
    const auto hit = env.affinity().resolve(d, util::now());
    REQUIRE(hit.has_value());
    if (turn == 0) {
      bound_session = hit->session_id;
      // The echoed header is the CURRENT body's computed id (§6.4 debug use).
      CHECK_EQ(std::string(r.headers.get("X-LLMP-Session").value_or("")), expected_session(body));
    } else {
      // Chain resolution: this turn's digest resolves to the session FIRST
      // bound — one conversation, one home regardless of the per-body id.
      CHECK_EQ(hit->session_id, bound_session);
    }
    msgs.emplace_back("assistant", "reply");
    msgs.emplace_back("user", "follow-up-" + std::to_string(turn));
  }
  cleanup.ok = true;
}

int main(int argc, char** argv) {
  resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

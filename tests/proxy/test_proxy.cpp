// proxy module unit suite — the frozen extracted surface of pipeline.hpp §1:
// classify (routes + wants_stream), parse_body (inspection rules), and
// translate_reject (llmp-spec §5.2 reject mapping). Pure tests: no sockets,
// no mockllama. Acceptance-level (loopback) coverage lives in the sibling
// test_classify_parse.cpp / test_auth.cpp / relay / queue / retry suites.
#include <cstddef>
#include <string>
#include <variant>

#include <llmp/core/router.hpp>
#include <llmp/json/json.hpp>
#include <llmp/proxy/pipeline.hpp>
#include <llmp/test/test.hpp>
#include <llmp/http/message.hpp>

using llmp::http::Bytes;
using llmp::http::Headers;
using llmp::http::Method;
using llmp::http::Request;
using llmp::json::Value;
using Reject = llmp::core::Reject;
using llmp::proxy::classify;
using llmp::proxy::Classified;
using llmp::proxy::parse_body;
using llmp::proxy::translate_reject;

namespace {

Request make_req(Method m, std::string_view target, std::string_view body = {}) {
  Request r;
  r.method = m;
  const size_t q = target.find('?');
  if (q == std::string_view::npos) {
    r.path = std::string(target);
  } else {
    r.path = std::string(target.substr(0, q));
    r.query = std::string(target.substr(q + 1));
  }
  if (!body.empty())
    r.body = Bytes(reinterpret_cast<const std::byte*>(body.data()),  // NOLINT
                   reinterpret_cast<const std::byte*>(body.data()) + body.size());  // NOLINT
  return r;
}

}  // namespace

TEST(classify_routes_matrix) {
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Post, "/v1/chat/completions")).kind),
           static_cast<int>(Classified::Kind::ChatCompletions));
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Post, "/v1/completions")).kind),
           static_cast<int>(Classified::Kind::Completions));
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Get, "/v1/models")).kind),
           static_cast<int>(Classified::Kind::Models));
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Get, "/health")).kind),
           static_cast<int>(Classified::Kind::Health));
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Get, "/stats")).kind),
           static_cast<int>(Classified::Kind::Stats));
  // Unknown paths — incl. near-misses and unknown /v1/* (NOT forwarded v1).
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Post, "/v1/chatcompletion")).kind),
           static_cast<int>(Classified::Kind::Unknown));
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Post, "/v1/embeddings")).kind),
           static_cast<int>(Classified::Kind::Unknown));
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Get, "/health/deep")).kind),
           static_cast<int>(Classified::Kind::Unknown));
  // The dashboard routes (v0.3). classify() reports them unconditionally:
  // whether --no-ui DISABLES serving them is the handler's decision, so the
  // path→route map stays a pure function of the path.
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Get, "/")).kind),
           static_cast<int>(Classified::Kind::Index));
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Get, "/ui")).kind),
           static_cast<int>(Classified::Kind::Ui));
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Get, "/ui/app.css")).kind),
           static_cast<int>(Classified::Kind::Ui));
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Get, "/ui/app.js")).kind),
           static_cast<int>(Classified::Kind::Ui));
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Get, "/stats/stream")).kind),
           static_cast<int>(Classified::Kind::StatsStream));
  // The asset table is exact-match, so nothing walks off it: no sibling path,
  // and no traversal (there is no filesystem to traverse TO).
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Get, "/ui/app.wasm")).kind),
           static_cast<int>(Classified::Kind::Unknown));
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Get, "/ui/../app.js")).kind),
           static_cast<int>(Classified::Kind::Unknown));
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Get, "/stats/streamed")).kind),
           static_cast<int>(Classified::Kind::Unknown));
  // Trailing slash canonicalizes to the same route (interpretation pinned in
  // pipeline.cpp: strip ONE trailing slash; root exempt).
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Post, "/v1/chat/completions/")).kind),
           static_cast<int>(Classified::Kind::ChatCompletions));
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Get, "/health/")).kind),
           static_cast<int>(Classified::Kind::Health));
  // Query strings never change classification.
  CHECK_EQ(static_cast<int>(classify(make_req(Method::Post, "/v1/chat/completions?foo=1")).kind),
           static_cast<int>(Classified::Kind::ChatCompletions));
}

TEST(classify_wants_stream) {
  // stream honored for BOTH proxyable kinds; false for everything else.
  CHECK(classify(make_req(Method::Post, "/v1/chat/completions",
                          R"({"model":"m","messages":[],"stream":true})"))
            .wants_stream);
  CHECK(classify(make_req(Method::Post, "/v1/completions",
                          R"({"model":"m","prompt":"hi","stream":true})"))
            .wants_stream);
  CHECK_FALSE(classify(make_req(Method::Post, "/v1/chat/completions",
                                R"({"model":"m","messages":[]})"))
                  .wants_stream);
  CHECK_FALSE(classify(make_req(Method::Post, "/v1/chat/completions",
                                R"({"model":"m","messages":[],"stream":false})"))
                  .wants_stream);
  // Unparseable / non-object body: no stream flag (parse_body 400s separately).
  CHECK_FALSE(classify(make_req(Method::Post, "/v1/chat/completions", "{oops")).wants_stream);
  CHECK_FALSE(classify(make_req(Method::Post, "/v1/chat/completions")).wants_stream);
  // Non-proxyable kinds: wants_stream false even with stream JSON present.
  const Classified models = classify(make_req(Method::Get, "/v1/models", R"({"stream":true})"));
  CHECK_EQ(static_cast<int>(models.kind), static_cast<int>(Classified::Kind::Models));
  CHECK_FALSE(models.wants_stream);
}

TEST(parse_body_rules) {
  const Request good = make_req(Method::Post, "/v1/chat/completions", R"({"a":1})");
  auto v = parse_body(good, 1 << 20);
  REQUIRE(std::holds_alternative<Value>(v));
  CHECK_EQ(std::get<Value>(v).at("a").as_int(0), 1);

  // Malformed JSON → error string (400 message).
  const Request bad = make_req(Method::Post, "/v1/chat/completions", "{oops");
  auto b = parse_body(bad, 1 << 20);
  CHECK(std::holds_alternative<std::string>(b));

  // Non-object JSON still PARSES (the digest step rejects it with 400 later).
  const Request scalar = make_req(Method::Post, "/v1/chat/completions", "5");
  CHECK(std::holds_alternative<Value>(parse_body(scalar, 1 << 20)));

  // Empty body → error (nothing to inspect).
  const Request empty = make_req(Method::Post, "/v1/chat/completions");
  CHECK(std::holds_alternative<std::string>(parse_body(empty, 1 << 20)));

  // Oversize vs max_json_bytes → error (413 is the Server's own §8 path; this
  // is the parse-time guard).
  const Request big = make_req(Method::Post, "/v1/chat/completions", std::string(64, 'x'));
  CHECK(std::holds_alternative<std::string>(parse_body(big, 16)));
  CHECK(std::holds_alternative<std::string>(  // ... and NOT parseable anyway
      parse_body(make_req(Method::Post, "/v1/chat/completions", std::string(100, 'x')), 1 << 20)));
}

TEST(translate_reject_table) {
  // llmp-spec §5.2 / proxy.md §2: QueueTimeout|BoundFull → 429, NoHealthy →
  // 503, Shutdown → 503; OpenAI-shaped body with the pinned type spellings.
  int status = 0;
  Value body;

  translate_reject(Reject::QueueTimeout, "queue", status, body);
  CHECK_EQ(status, 429);
  CHECK_EQ(body.at("error").at("type").as_string(), "llmp_queue_timeout");

  translate_reject(Reject::BoundFull, "full", status, body);
  CHECK_EQ(status, 429);  // "maps to 429 like QueueTimeout" (§5.2)
  CHECK_EQ(body.at("error").at("type").as_string(), "llmp_queue_timeout");

  translate_reject(Reject::NoHealthyBackend, "down", status, body);
  CHECK_EQ(status, 503);
  CHECK_EQ(body.at("error").at("type").as_string(), "llmp_no_backends");

  translate_reject(Reject::Shutdown, "bye", status, body);
  CHECK_EQ(status, 503);
  // No Shutdown type exists in the §2 list → server_error (REPORTED).
  CHECK_EQ(body.at("error").at("type").as_string(), "server_error");

  // Shape everywhere: message + type + code keys under "error".
  CHECK(body.at("error").has("message"));
  CHECK(body.at("error").at("message").as_string() == "bye");
  CHECK(body.at("error").has("code"));
}

TEST_MAIN()

// proxy §3 acceptance — auth (llmp-spec §3 table / proxy.md §2 step 1):
// keyless = open proxy; with --api-key: correct Bearer passes, wrong key /
// missing header / non-Bearer scheme → 401 OpenAI-shaped; /health exempt;
// ALL other routes gated (incl. /v1/models and unknown paths).
#include <string>

#include <llmp/test/test.hpp>

#include "proxy_test.hpp"

using namespace ptest;

TEST(auth_keyless_open) {
  ProxyEnv env;
  Cleanup cleanup{.mocks = {}, .env = &env};
  // No backends: a valid chat request proves auth did NOT block (it reaches
  // routing → 503 llmp_no_backends).
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  auto c = client_for(env.port());

  const Resp chat = post_json(c, "/v1/chat/completions", chat_body("hi", false));
  CHECK_EQ(chat.status, 503);  // no backends, but auth let it through
  CHECK_EQ(err_type(chat), "llmp_no_backends");
  CHECK_EQ(get_path(c, "/health").status, 200);
  CHECK_EQ(get_path(c, "/v1/models").status, 200);
  cleanup.ok = true;
}

TEST(auth_single_key_matrix) {
  ProxyEnv env;
  Cleanup cleanup{.mocks = {}, .env = &env};
  env.opts().api_keys = {"s3cret"};
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  auto c = client_for(env.port());

  const http::Headers good = [] {
    http::Headers h;
    h.add("Authorization", "Bearer s3cret");
    return h;
  }();
  const http::Headers wrong_key = [] {
    http::Headers h;
    h.add("Authorization", "Bearer nope");
    return h;
  }();
  const http::Headers no_bearer = [] {
    http::Headers h;
    h.add("Authorization", "s3cret");  // missing "Bearer " scheme
    return h;
  }();
  const http::Headers other_scheme = [] {
    http::Headers h;
    h.add("Authorization", "Basic c2VjcmV0");
    return h;
  }();

  // Good key → passes the gate (503 = no backends, NOT 401).
  const Resp ok = post_json(c, "/v1/chat/completions", chat_body("hi", false), good);
  CHECK_EQ(ok.status, 503);
  CHECK_EQ(get_path(c, "/v1/models", good).status, 200);
  CHECK_EQ(get_path(c, "/stats", good).status, 200);

  for (const auto& hdrs : {wrong_key, no_bearer, other_scheme, http::Headers{}}) {
    const Resp r = post_json(c, "/v1/chat/completions", chat_body("hi", false), hdrs);
    CHECK_EQ(r.status, 401);
    CHECK_EQ(err_type(r), "authentication_error");
    CHECK(r.headers.get("Content-Type").value_or("").find("application/json") !=
          std::string::npos);
    CHECK(!err_message(r).empty());
    // Gated routes are gated for EVERY method: /v1/models too.
    CHECK_EQ(get_path(c, "/v1/models", hdrs).status, 401);
    // Unknown paths route to 404 BEFORE auth (llmp-spec §4.3 step 2 order:
    // "path route; auth check" — proxy.md scopes the auth step to proxyable
    // requests). Pinned here; ambiguity reported.
    CHECK_EQ(get_path(c, "/nope", hdrs).status, 404);
  }

  // /health is exempt — always 200 with no key.
  CHECK_EQ(get_path(c, "/health").status, 200);
  // ... and accepts a good key too (header just ignored there).
  CHECK_EQ(get_path(c, "/health", good).status, 200);
  cleanup.ok = true;
}

TEST(auth_multiple_keys) {
  ProxyEnv env;
  Cleanup cleanup{.mocks = {}, .env = &env};
  env.opts().api_keys = {"key-a", "key-b"};
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  auto c = client_for(env.port());
  http::Headers ha;
  ha.add("Authorization", "Bearer key-a");
  http::Headers hb;
  hb.add("Authorization", "Bearer key-b");
  http::Headers hc;
  hc.add("Authorization", "Bearer key-c");
  CHECK_EQ(get_path(c, "/v1/models", ha).status, 200);
  CHECK_EQ(get_path(c, "/v1/models", hb).status, 200);
  CHECK_EQ(get_path(c, "/v1/models", hc).status, 401);
  cleanup.ok = true;
}

TEST_MAIN()

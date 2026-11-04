// proxy §3 acceptance — non-streaming relay (llmp-spec §8 preservation
// invariant): status + body bytes preserved verbatim; header set equal
// modulo hop-by-hop removal + X-LLMP-Backend; backend 4xx/5xx pass-through
// verbatim (informational, NOT llmp queue errors); CL-backend → llmp CL-or-
// chunked with equal body; HEAD to llmp endpoints → head only, no body.
//
// The canned-response backend is a tiny in-test http::Server (mockllama is
// deterministic but stamps created/timing per response, so exact byte-equals
// needs canned bytes). mockllama covers the realistic happy path.
#include <string>
#include <thread>
#include <vector>

#include <llmp/http/server.hpp>
#include <llmp/test/test.hpp>

#include "proxy_test.hpp"

using namespace ptest;

namespace {

// Minimal scripted backend: maps path → exact (status, headers, body).
class CannedBackend {
 public:
  struct Canned {
    int status;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
  };
  explicit CannedBackend(std::vector<std::pair<std::string, Canned>> routes)
      : routes_(std::move(routes)) {}
  ~CannedBackend() { stop(); }

  bool start() {
    if (!server_.listen("127.0.0.1", 0, err_)) return false;
    th_ = std::thread([this] {
      server_.serve([this](http::Request&& r, http::Server::Sink& s) {
                        for (const auto& [path, c] : routes_) {
                          if (r.path != path) continue;
                          http::Headers h;
                          for (const auto& [k, v] : c.headers) h.add(k, v);
                          h.add("Content-Length", std::to_string(c.body.size()));
                          s.write_head(c.status, h);
                          s.write_chunk(span_of(c.body));
                          return;
                        }
                        const std::string nf = "{\"error\":\"nope\"}";
                        http::Headers h;
                        h.add("Content-Type", "application/json");
                        h.add("Content-Length", std::to_string(nf.size()));
                        s.write_head(404, h);
                        s.write_chunk(span_of(nf));
                      }); });
    return true;
  }
  void stop() {
    server_.stop();
    if (th_.joinable()) th_.join();
  }
  uint16_t port() const { return server_.port(); }

 private:
  std::vector<std::pair<std::string, Canned>> routes_;
  http::Server server_;
  std::thread th_;
  std::string err_;
};

const char* kChatBody = R"({"model":"m","messages":[{"role":"user","content":"ping"}]})";

}  // namespace

TEST(relay_status_body_headers_verbatim) {
  CannedBackend backend({
      {"/v1/chat/completions",
       {418,
        {{"Content-Type", "application/json"},
         {"X-Backend-Marker", "teapot-42"},
         {"Keep-Alive", "timeout=7"},   // hop-by-hop → MUST be stripped
         {"Upgrade", "h2c"}},           // hop-by-hop → MUST be stripped
        std::string("{\"teapot\":true,\"bytes\":\"exactly\\u0020these\"}")}},
  });
  REQUIRE(backend.start());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {}, .env = &env};
  env.add_backend("canned", backend.port(), 1, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  const Resp r = post_json(c, "/v1/chat/completions", kChatBody);
  CHECK_EQ(r.transport_ok, true);
  CHECK_EQ(r.status, 418);                       // status verbatim
  CHECK_EQ(r.body, std::string("{\"teapot\":true,\"bytes\":\"exactly\\u0020these\"}"));  // bytes verbatim
  CHECK_EQ(std::string(r.headers.get("X-Backend-Marker").value_or("")), "teapot-42");  // preserved
  CHECK_FALSE(r.headers.contains("Keep-Alive"));  // hop-by-hop stripped (§8)
  CHECK_FALSE(r.headers.contains("Upgrade"));
  CHECK_FALSE(r.headers.contains("Transfer-Encoding"));
  CHECK_EQ(std::string(r.headers.get("X-LLMP-Backend").value_or("")), "canned");

  // HEAD to llmp-generated endpoints: head only, no body (raw socket).
  const std::string head_raw = raw_request(
      env.port(), "HEAD /v1/models HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
  const auto [hh, hb] = split_http(head_raw);
  CHECK_CONTAINS(hh, "200");
  CHECK_EQ(hb.size(), 0U);
  const std::string stats_head = raw_request(
      env.port(), "HEAD /stats HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
  CHECK_CONTAINS(split_http(stats_head).first, "200");
  CHECK_EQ(split_http(stats_head).second.size(), 0U);
  cleanup.ok = true;
}

TEST(relay_backend_4xx_5xx_verbatim) {
  const std::string busy = R"({"error":{"message":"mock busy","type":"rate_limit"}})";
  const std::string oops = R"({"error":{"message":"boom","type":"server"}})";
  CannedBackend backend({
      {"/v1/chat/completions", {429, {{"Content-Type", "application/json"}}, busy}},
      {"/v1/completions", {500, {{"Content-Type", "application/json"}}, oops}},
  });
  REQUIRE(backend.start());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {}, .env = &env};
  env.add_backend("canned", backend.port(), 1, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  // A BACKEND's 429 is informational — relayed verbatim; llmp does NOT inject
  // its queue-error shape or Retry-After there (proxy.md §Retry note).
  const Resp r429 = post_json(c, "/v1/chat/completions", kChatBody);
  CHECK_EQ(r429.status, 429);
  CHECK_EQ(r429.body, busy);
  CHECK_FALSE(r429.headers.contains("Retry-After"));
  CHECK_EQ(err_type(r429), "rate_limit");  // backend's type survives verbatim

  const Resp r500 = post_json(c, "/v1/completions",
                              R"({"model":"m","prompt":"x"})");
  CHECK_EQ(r500.status, 500);
  CHECK_EQ(r500.body, oops);
  cleanup.ok = true;
}

TEST(relay_backend_header_opt_out) {
  CannedBackend backend({
      {"/v1/chat/completions", {200, {{"Content-Type", "application/json"}}, "{}"}},
  });
  REQUIRE(backend.start());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {}, .env = &env};
  env.opts().send_backend_header = false;  // --no-backend-header (§8)
  env.add_backend("canned", backend.port(), 1, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());
  const Resp r = post_json(c, "/v1/chat/completions", kChatBody);
  CHECK_EQ(r.status, 200);
  CHECK_FALSE(r.headers.contains("X-LLMP-Backend"));
  cleanup.ok = true;
}

TEST(relay_cl_backend_body_equal_mockllama) {
  // Realistic CL non-stream response via mockllama: llmp may replay CL or
  // re-frame chunked — BOTH legal; body content may NOT change (§8).
  MockProc mock({"--port", "0", "--slots", "1", "--tokens", "3"});
  REQUIRE_MSG(mock.started() && mock.port() > 0, "mockllama did not start");
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 1, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  const Resp via_llmp = post_json(c, "/v1/chat/completions", chat_body("hi", false));
  REQUIRE(via_llmp.transport_ok);
  CHECK_EQ(via_llmp.status, 200);
  const auto j = resp_json(via_llmp);
  CHECK_EQ(std::string(j.at("choices").at(0).at("message").at("content").as_string()),
           "tok0 tok1 tok2 ");  // deterministic mockllama text (§2)
  CHECK_EQ(std::string(j.at("object").as_string()), "chat.completion");
  CHECK_EQ(std::string(via_llmp.headers.get("X-LLMP-Backend").value_or("")), "m");
  // Framing is llmp's own: CL equal OR chunked — and body parses identical.
  const bool framed_ok =
      via_llmp.headers.contains("Content-Length") ||
      std::string(via_llmp.headers.get("Transfer-Encoding").value_or("")) == "chunked";
  CHECK(framed_ok);

  // Same request DIRECT vs via llmp: body-equal modulo volatile stamps
  // (created / timing_ms differ per response; structure + content equal).
  auto direct_client = client_for(mock.port());
  auto direct = post_json(direct_client, "/v1/chat/completions",
                          chat_body("hi", false));
  REQUIRE(direct.transport_ok);
  const auto jd = resp_json(direct);
  CHECK_EQ(std::string(jd.at("choices").at(0).at("message").at("content").as_string()),
           std::string(j.at("choices").at(0).at("message").at("content").as_string()));
  CHECK_EQ(jd.at("usage").at("completion_tokens").as_int(0),
           j.at("usage").at("completion_tokens").as_int(0));
  cleanup.ok = true;
}

int main(int argc, char** argv) {
  resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

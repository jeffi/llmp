// proxy §3/§5.3 acceptance for the dashboard lane (v0.3): the /ui document and
// its embedded assets are public and carry their own hardening headers, the
// READ credential is separate from the API key in BOTH directions (a token must
// not spend inference, and the key must never be needed by the page), the SSE
// stream frames the same /stats document, and --no-ui removes the push channel
// without touching the document.
#include <chrono>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <llmp/http/sse.hpp>
#include <llmp/json/json.hpp>
#include <llmp/test/test.hpp>
#include <llmp/util/str.hpp>

#include "proxy_test.hpp"

using namespace ptest;

namespace {

// A raw streaming reader: http::Client is request/response shaped and would
// wait for a body that a status stream keeps producing on purpose. So the
// stream is read the way a browser does — read until the frame you were waiting
// for shows up, or the deadline gives up.
class StreamRead {
 public:
  explicit StreamRead(uint16_t port) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ok_ = ::connect(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;  // NOLINT
  }
  ~StreamRead() {
    if (fd_ >= 0) ::close(fd_);
  }
  StreamRead(const StreamRead&) = delete;
  StreamRead& operator=(const StreamRead&) = delete;
  bool ok() const { return ok_; }
  void close() {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

  bool send_request(const std::string& text) {
    size_t sent = 0;
    while (sent < text.size()) {
      const ssize_t n = ::send(fd_, text.data() + sent, text.size() - sent, 0);
      if (n <= 0) return false;
      sent += static_cast<size_t>(n);
    }
    return true;
  }

  // Reads until pred(bytes so far) is true. False = the deadline passed (or the
  // peer closed) with the predicate still unsatisfied.
  bool read_until(const std::function<bool()>& pred, int ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!pred()) {
      const auto left_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                                std::chrono::steady_clock::now())
              .count();
      if (left_ms <= 0) return false;
      const int slice = left_ms > 200 ? 200 : static_cast<int>(left_ms);
      pollfd p{fd_, POLLIN, 0};
      const int r = ::poll(&p, 1, slice);
      if (r < 0) return false;
      if (r == 0) continue;
      char tmp[4096];
      const ssize_t n = ::recv(fd_, tmp, sizeof tmp, 0);
      if (n <= 0) {
        closed_ = true;
        return pred();
      }
      buf_.append(tmp, static_cast<size_t>(n));
    }
    return true;
  }
  bool peer_closed() const { return closed_; }
  const std::string& bytes() const { return buf_; }

  // Everything after the response head.
  std::string body() const {
    const size_t e = buf_.find("\r\n\r\n");
    return e == std::string::npos ? std::string() : buf_.substr(e + 4);
  }

 private:
  int fd_ = -1;
  bool ok_ = false;
  bool closed_ = false;
  std::string buf_;
};

std::string get_text(uint16_t port, std::string_view path, std::string_view extra_headers,
                     std::string_view connection = "close") {
  std::string req = "GET ";
  req += path;
  req += " HTTP/1.1\r\nHost: x\r\nConnection: ";
  req += connection;
  req += "\r\n";
  req += extra_headers;
  req += "\r\n";
  return raw_request(port, req);
}

std::string header_of(std::string_view head, std::string_view name) {
  const size_t n = head.find("\r\n\r\n");
  const std::string block(n == std::string::npos ? head : head.substr(0, n));
  size_t pos = 0;
  while ((pos = block.find(name, pos)) != std::string::npos) {
    const size_t colon = block.find(':', pos);
    if (colon == std::string::npos) break;
    if (util::iequals(std::string_view(block).substr(pos, colon - pos), name)) {
      size_t v = colon + 1;
      while (v < block.size() && block[v] == ' ') ++v;
      const size_t e = block.find("\r\n", v);
      return block.substr(v, e == std::string::npos ? std::string::npos : e - v);
    }
    pos = colon;
  }
  return {};
}

// Count of SSE frames of a given kind in a raw stream body.
int frames_of(std::string_view body, std::string_view kind) {
  const std::string needle = "event: " + std::string(kind) + "\n";
  int n = 0;
  for (size_t pos = 0; (pos = body.find(needle, pos)) != std::string::npos; ++pos) ++n;
  return n;
}

std::string sse_data_of(std::string_view body, std::string_view kind) {
  const std::string needle = "event: " + std::string(kind) + "\ndata: ";
  const size_t pos = body.find(needle);
  if (pos == std::string::npos) return {};
  const size_t start = pos + needle.size();
  const size_t end = body.find("\n\n", start);
  return std::string(body.substr(start, end - start));
}

std::string id_before(std::string_view body, std::string_view kind) {
  const std::string needle = "event: " + std::string(kind);
  const size_t pos = body.find(needle);
  if (pos == std::string::npos) return {};
  const size_t id = body.rfind("id: ", pos);
  if (id == std::string::npos) return {};
  const size_t e = body.find('\n', id);
  return std::string(body.substr(id + 4, e - id - 4));
}

}  // namespace

TEST(ui_document_and_assets_are_public_and_hardened) {
  MockProc mock({"--port", "0", "--slots", "1"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 1, 1.0);
  env.opts().ui_token = "readtok";
  env.opts().api_keys = {"inferkey"};  // the page must never need THIS one
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();

  // / is a redirect, not a second copy of the page: the asset links are
  // absolute, so the document has exactly one home.
  const std::string root = get_text(env.port(), "/", "");
  CHECK_CONTAINS(split_http(root).first, "302");
  CHECK_EQ(header_of(root, "Location"), "/ui");

  const std::string doc = get_text(env.port(), "/ui", "");
  const auto [head, body] = split_http(doc);
  CHECK_CONTAINS(head, "200");
  CHECK_CONTAINS(head, "text/html");
  // CSP default-deny with 'self' only is what makes the token injection safe:
  // there is no inline script and no third-party origin to run it from.
  CHECK_CONTAINS(head, "Content-Security-Policy");
  CHECK_CONTAINS(head, "script-src 'self'");
  CHECK_CONTAINS(head, "default-src 'none'");
  CHECK_CONTAINS(head, "nosniff");
  CHECK_CONTAINS(head, "no-store");  // the document carries the token
  // The token is substituted, the placeholder is gone, and the API key is
  // nowhere in what a browser can read.
  CHECK_CONTAINS(body, "content=\"readtok\"");
  CHECK_TRUE(body.find("__LLMP_UI_TOKEN__") == std::string::npos);
  CHECK_TRUE(body.find("inferkey") == std::string::npos);

  for (const auto& [path, type] : std::vector<std::pair<std::string, std::string>>{
           {"/ui/app.css", "text/css"}, {"/ui/app.js", "text/javascript"}}) {
    const std::string raw = get_text(env.port(), path, "");
    const auto [h, b] = split_http(raw);
    CHECK_CONTAINS(h, "200");
    CHECK_CONTAINS(h, type);
    // Fixed bytes, no secret: an asset must not be able to leak the credential.
    CHECK_TRUE(b.find("readtok") == std::string::npos);
    CHECK_CONTAINS(h, "Content-Length");
  }

  // No credential is presented anywhere above: the page is public by design (it
  // is what puts llmp in a browser URL bar), and every DATA route stays gated.
  // HEAD gets the head only, including the document.
  const std::string head_only = raw_request(
      env.port(), "HEAD /ui HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
  CHECK_CONTAINS(split_http(head_only).first, "200");
  CHECK_EQ(split_http(head_only).second.size(), 0U);

  // The asset table is exact-match, so an unknown sibling 404s rather than
  // being resolved anywhere.
  CHECK_CONTAINS(split_http(get_text(env.port(), "/ui/app.wasm", "")).first, "404");
  CHECK_CONTAINS(split_http(get_text(env.port(), "/ui/../ui/app.js", "")).first, "404");
  cleanup.ok = true;
}

TEST(no_ui_disables_the_page_and_stream_but_not_the_document) {
  MockProc mock({"--port", "0", "--slots", "1"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 1, 1.0);
  env.opts().ui = false;
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  for (std::string_view p : {"/", "/ui", "/ui/app.css", "/ui/app.js"})
    CHECK_CONTAINS(split_http(get_text(env.port(), p, "")).first, "404");
  StreamRead s(env.port());
  REQUIRE(s.ok());
  REQUIRE(s.send_request("GET /stats/stream HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));
  // Wait for a COMPLETE body, not for the status line: "404" is already in the
  // head, so waiting on it hands back a head-only read and the assertion below
  // races the body write (a flake that looked like a missing message).
  REQUIRE(s.read_until([&] { return s.body().find('}') != std::string::npos; }, 3000));
  CHECK_CONTAINS(s.bytes(), "404");
  CHECK_CONTAINS(s.body(), "disabled");

  // /stats is the debugging surface it has been since v0.1: --no-ui removes the
  // pretty picture and the push channel, never the data.
  CHECK_EQ(get_path(c, "/stats").status, 200);
  cleanup.ok = true;
}

TEST(read_lane_separates_the_token_from_the_key) {
  MockProc mock({"--port", "0", "--slots", "1", "--tokens", "4"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 1, 1.0);
  env.opts().ui_token = "readtok";
  env.opts().api_keys = {"inferkey"};
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  http::Headers none;
  http::Headers with_key;
  with_key.add("Authorization", "Bearer inferkey");
  http::Headers with_token;
  with_token.add("Authorization", "Bearer readtok");
  http::Headers with_junk;
  with_junk.add("Authorization", "Bearer nope");

  // Read lane: either credential, and neither when both are configured wrongly.
  CHECK_EQ(get_path(c, "/stats", none).status, 401);
  CHECK_EQ(get_path(c, "/stats", with_junk).status, 401);
  CHECK_EQ(get_path(c, "/stats", with_key).status, 200);
  CHECK_EQ(get_path(c, "/stats", with_token).status, 200);

  // The dashboard token CANNOT spend inference. This is the whole point of a
  // second credential: the page can poll /stats forever and never be able to
  // answer "what happens if a browser tab can burn the GPU?".
  CHECK_EQ(post_json(c, "/v1/chat/completions", chat_body("hi", false), with_token).status, 401);
  CHECK_EQ(post_json(c, "/v1/chat/completions", chat_body("hi", false), with_key).status, 200);
  CHECK_EQ(post_json(c, "/v1/chat/completions", chat_body("hi", false), none).status, 401);

  // /v1/models is a /v1 route, not a stats route: key only.
  CHECK_EQ(get_path(c, "/v1/models", with_token).status, 401);
  CHECK_EQ(get_path(c, "/v1/models", with_key).status, 200);

  // /health stays public: a liveness probe cannot be asked to hold a secret.
  CHECK_EQ(get_path(c, "/health", none).status, 200);
  cleanup.ok = true;
}

TEST(open_server_leaves_stats_open) {
  // No API key and no token configured: /stats has been unauthenticated since
  // v0.1, and `curl localhost:8108/stats` must keep working after the dashboard
  // exists (the token is what protects a PROTECTED port, not a promise to lock
  // every port).
  MockProc mock({"--port", "0", "--slots", "1"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 1, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  CHECK_EQ(get_path(c, "/stats", http::Headers{}).status, 200);
  CHECK_EQ(get_path(c, "/stats?since=0", http::Headers{}).status, 200);
  StreamRead s(env.port());
  REQUIRE(s.ok());
  REQUIRE(s.send_request("GET /stats/stream HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));
  REQUIRE(s.read_until([&] { return s.bytes().find("event: snapshot") != std::string::npos; },
                       4000));
  cleanup.ok = true;
}

TEST(stream_frames_the_document_then_the_events) {
  MockProc mock({"--port", "0", "--slots", "2", "--tokens", "6"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 2, 1.0);
  env.opts().ui_interval = util::Duration{200};  // tick cadence, fast for a test
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  StreamRead s(env.port());
  REQUIRE(s.ok());
  REQUIRE(s.send_request("GET /stats/stream HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));

  // Head: an SSE body, chunked (no Content-Length on a stream that has no end),
  // unbuffered for anything sitting between llmp and the browser.
  REQUIRE(s.read_until([&] { return s.bytes().find("\r\n\r\n") != std::string::npos; }, 4000));
  const std::string head = s.bytes().substr(0, s.bytes().find("\r\n\r\n"));
  CHECK_CONTAINS(head, "200");
  CHECK_CONTAINS(head, "text/event-stream");
  CHECK_CONTAINS(head, "chunked");
  CHECK_CONTAINS(head, "no-store");

  // The reconnect cadence is announced before any data frame, so a client that
  // loses the stream comes back on the server's schedule rather than its own.
  CHECK_TRUE(s.read_until([&] { return s.bytes().find("retry: 1000") != std::string::npos; },
                          4000));

  // Frame 1 is the whole document, so a reader that knows nothing can render.
  REQUIRE(s.read_until([&] { return s.bytes().find("event: snapshot") != std::string::npos; },
                       4000));
  const json::Value snap = [&] {
    // `p` is NOT const: on a const variant get_if hands back a const pointer, so
    // std::move(*v) below would bind only to the copy ctor — a move that copies
    // (gcc's -Wredundant-move fails the build over it, correctly).
    auto p = json::parse(sse_data_of(s.body(), "snapshot"));
    if (auto* v = std::get_if<json::Value>(&p)) return std::move(*v);
    return json::Value();
  }();
  CHECK_TRUE(snap.has("schema") && snap.has("meta") && snap.has("backends"));
  CHECK_TRUE(snap.has("live") && snap.has("recent") && snap.has("events"));
  CHECK_TRUE(snap.has("bindings_view") && snap.has("capabilities"));
  // v0.3 aggregate stats (llmp-spec §5.3): the load windows and the ledger are on
  // the document a reader renders first, and the document says WHICH rate made its
  // usd_priced.
  CHECK_TRUE(snap.has("fleet") && snap.at("fleet").has("totals"));
  CHECK_TRUE(snap.at("meta").has("cost"));
  CHECK_TRUE(snap.at("meta").at("cost").has("usd_per_m_completion") &&
             snap.at("meta").at("cost").has("usd_per_m_cache_read"));
  CHECK_TRUE(snap.at("backends").at(size_t{0}).has("tps_smooth") &&
             snap.at("backends").at(size_t{0}).has("totals"));
  // The snapshot carries an id, and it is the reader's resume cursor.
  CHECK_FALSE(id_before(s.body(), "snapshot").empty());

  // Then traffic: each status event becomes its own frame, and the volatile
  // subset keeps arriving on --ui-interval.
  CHECK_EQ(post_json(c, "/v1/chat/completions", chat_body("stream me please", false),
                     http::Headers{})
               .status,
           200);
  REQUIRE(s.read_until([&] { return s.bytes().find("event: event") != std::string::npos; },
                       4000));
  REQUIRE(s.read_until([&] { return s.bytes().find("event: tick") != std::string::npos; },
                       4000));
  const std::string tick = sse_data_of(s.body(), "tick");
  const auto tp = json::parse(tick);
  REQUIRE_MSG(std::holds_alternative<json::Value>(tp), "tick frame is not JSON: " + tick);
  const json::Value& t = std::get<json::Value>(tp);
  // A tick is ?view=core: the parts that move, and nothing that does not.
  CHECK_TRUE(t.has("backends") && t.has("live") && t.has("requests_in_flight"));
  CHECK_FALSE(t.has("meta") || t.has("recent") || t.has("events") ||
              t.has("bindings_view"));

  // `fleet` is INSIDE that cut, and this is the assertion that proves it: the
  // header's tok/s tile, its load averages and the "since start" panel read this
  // block, so a tick that omitted it would leave a streaming page showing the
  // snapshot's rate and ledger until the reader reloaded. The request above has
  // already returned 200, so the ledger is not merely present — it is notched,
  // which is what distinguishes a live fleet figure from a stale copy.
  REQUIRE_MSG(t.has("fleet"), "tick frame carries no fleet block: " + tick);
  const json::Value& f = t.at("fleet");
  CHECK_TRUE(f.at("tps_now").is_number() && f.at("tps_smooth").is_number() &&
             f.at("tps_15s").is_number() && f.at("tps_1m").is_number() &&
             f.at("tps_peak").is_number());
  CHECK_TRUE(f.at("totals").at("requests").as_int() >= 1);
  CHECK_TRUE(f.at("totals").at("tokens_out").as_int() >= 1);
  // The same on the backend's own card: it shows its line, not the fleet's.
  const json::Value& bt = t.at("backends").at(size_t{0}).at("totals");
  CHECK_TRUE(bt.at("requests").as_int() >= 1);
  CHECK_TRUE(t.at("backends").at(size_t{0}).has("tps_15m"));

  // The event frames are the JSONL record shape plus seq/t (status.md §3), so
  // one event type lands in both contracts at once.
  const std::string ev = sse_data_of(s.body(), "event");
  const auto ep = json::parse(ev);
  REQUIRE(std::holds_alternative<json::Value>(ep));
  const json::Value& e = std::get<json::Value>(ep);
  CHECK_TRUE(e.has("seq") && e.has("t") && e.has("ev"));
  CHECK_EQ(std::string(e.at("ev").as_string()), "bind");
  CHECK_TRUE(frames_of(s.body(), "event") >= 1);
  cleanup.ok = true;
}

TEST(stream_resumes_from_the_readers_cursor) {
  MockProc mock({"--port", "0", "--slots", "1", "--tokens", "4"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 1, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());
  CHECK_EQ(post_json(c, "/v1/chat/completions", chat_body("first", false), http::Headers{}).status,
           200);

  // Learn the newest seq the ring has delivered...
  const auto all = env.status_model().events_since(0);
  REQUIRE(!all.empty());
  const uint64_t newest = all.back().seq;

  // ...then resume from a cursor in the middle: the catch-up ring must contain
  // only what came after it (that is what Last-Event-ID is for).
  const uint64_t mid = newest > 1 ? newest - 1 : 0;
  StreamRead s(env.port());
  REQUIRE(s.ok());
  REQUIRE(s.send_request("GET /stats/stream HTTP/1.1\r\nHost: x\r\nLast-Event-ID: " +
                         std::to_string(mid) + "\r\nConnection: close\r\n\r\n"));
  REQUIRE(s.read_until([&] { return s.bytes().find("event: snapshot") != std::string::npos; },
                       4000));
  const std::string data = sse_data_of(s.body(), "snapshot");
  const auto p = json::parse(data);
  REQUIRE(std::holds_alternative<json::Value>(p));
  const json::Value& doc = std::get<json::Value>(p);
  for (size_t i = 0; i < doc.at("events").size(); ++i)
    CHECK_TRUE(doc.at("events").at(i).at("seq").as_int() > static_cast<int64_t>(mid));

  // A cursor from a PREVIOUS run of llmp (seq restarts at 1 on a restart) is not
  // a resume point: treating it as one would freeze the reader's log forever.
  StreamRead stale(env.port());
  REQUIRE(stale.ok());
  REQUIRE(stale.send_request(
      "GET /stats/stream HTTP/1.1\r\nHost: x\r\nLast-Event-ID: 999999\r\nConnection: "
      "close\r\n\r\n"));
  REQUIRE(stale.read_until(
      [&] { return stale.bytes().find("event: snapshot") != std::string::npos; }, 4000));
  const std::string stale_id = id_before(stale.body(), "snapshot");
  CHECK_TRUE(stale_id != "999999");
  CHECK_TRUE(stale_id.size() <= 3U);  // re-baselined to what this run issued
  cleanup.ok = true;
}

TEST(stream_cap_is_a_503_the_client_can_retry) {
  MockProc mock({"--port", "0", "--slots", "1"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 1, 1.0);
  env.opts().ui_max_streams = 1;
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  StreamRead first(env.port());
  REQUIRE(first.ok());
  REQUIRE(first.send_request(
      "GET /stats/stream HTTP/1.1\r\nHost: x\r\nConnection: keep-alive\r\n\r\n"));
  REQUIRE(first.read_until(
      [&] { return first.bytes().find("event: snapshot") != std::string::npos; }, 4000));

  // Every stream holds a connection worker (a thread), so the cap is a real
  // resource limit and 503 + Retry-After is the honest answer: the tab will
  // reconnect, and until then the panel says it is stale rather than lying.
  StreamRead second(env.port());
  REQUIRE(second.ok());
  REQUIRE(second.send_request(
      "GET /stats/stream HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));
  // Wait for the complete body before reading the explanation out of it: "503"
  // is in the status line, and the flag name the message names is in the body —
  // a head-only read would make that assertion depend on socket timing.
  REQUIRE(second.read_until(
      [&] { return second.body().find('}') != std::string::npos; }, 4000));
  CHECK_CONTAINS(second.bytes(), "503");
  CHECK_CONTAINS(second.bytes(), "Retry-After");
  CHECK_CONTAINS(second.body(), "--ui-max-streams");

  // Capped streams do not take the data endpoint down with them.
  CHECK_EQ(get_path(c, "/stats").status, 200);

  // Dropping the first frees the slot for the next reader. The release is not
  // synchronous with close(): the worker notices the gone peer on its next
  // slice, so this retries — a stream that never noticed would leave the cap
  // permanently exhausted, with dead tabs holding every slot.
  first.close();
  bool freed = false;
  for (int i = 0; i < 20 && !freed; ++i) {
    StreamRead third(env.port());
    if (!third.ok() ||
        !third.send_request(
            "GET /stats/stream HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"))
      break;
    freed = third.read_until(
        [&] { return third.bytes().find("event: snapshot") != std::string::npos; }, 500);
    if (!freed) std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  CHECK_TRUE(freed);
  cleanup.ok = true;
}

TEST(stream_max_age_closes_the_response_cleanly) {
  MockProc mock({"--port", "0", "--slots", "1"});
  REQUIRE(mock.started());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 1, 1.0);
  env.opts().ui_stream_max_age = util::Duration{400};
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();

  // A stream that ages out must END its chunked body, not stop mid-frame: a
  // reader that sees a truncated transfer cannot tell "the server rotated this
  // connection" apart from "the bytes were lost", and a browser reconnects
  // either way — but only a clean close is an honest one.
  StreamRead s(env.port());
  REQUIRE(s.ok());
  REQUIRE(s.send_request(
      "GET /stats/stream HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));
  REQUIRE(s.read_until([&] { return s.peer_closed(); }, 5000));
  CHECK_CONTAINS(s.bytes(), "max age");
  CHECK_TRUE(s.body().find("0\r\n\r\n") != std::string::npos);
  CHECK_TRUE(s.body().find("event: snapshot") != std::string::npos);
  cleanup.ok = true;
}

int main(int argc, char** argv) {
  resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

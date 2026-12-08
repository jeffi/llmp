// tests/integration — the dashboard lane as an OPERATOR sees it: the llmp binary
// started with nothing but flags, its own log as the only place the minted read
// token exists, and the page + data endpoints reached over plain HTTP.
//
// The pipeline-level suite (tests/proxy/test_ui.cpp) proves the routing and the
// stream framing; this pins the two things only app wiring can get wrong:
//
//   1. the token is MINTED when a secret exists to keep out of a browser, is
//      printed exactly once to stderr (the operator's only copy), and reaches
//      the page — while the API key itself never appears in any byte the browser
//      can read, and the token cannot spend inference in either direction;
//   2. /stats "clients_active" is a real number (§5.3 pinned field): it counts
//      the connections open to llmp, so a monitoring page can see a caller pile
//      up. It lives in main.cpp's gauge pull, where nothing else can see it;
//   3. the KV panel's chain (poller → SlotsCache → gauge pull → document) runs
//      with the default flags, and says "off" instead of disappearing when
//      --no-ui-slots turns the polling off.
#include <memory>
#include <string>
#include <vector>

#include "proc_env.hpp"

using namespace itest;

namespace {

// The token as the operator has to find it: in the banner they are told to read.
std::string minted_token(const std::string& log) {
  const std::string needle = "dashboard token (read-only: /stats, /stats/stream) ";
  const size_t at = log.find(needle);
  if (at == std::string::npos) return {};
  size_t end = at + needle.size();
  while (end < log.size() && std::isxdigit(static_cast<unsigned char>(log[end]))) ++end;
  return log.substr(at + needle.size(), end - at - needle.size());
}

std::string bearer(std::string_view token) {
  return "Authorization: Bearer " + std::string(token) + "\r\n";
}

// The harness's wait_backends_healthy() reads /stats with no credential, which a
// port that HAS one now refuses — by design, so the credential is what it says
// it is. The same check through the read credential instead: a fresh connection
// per poll, closed at the end of each iteration, so the probe cannot be what
// keeps a slot busy.
bool backends_up(uint16_t port, std::string_view token, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    RawConn c;
    if (!c.connect(port) || !c.get("/stats", bearer(token))) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      continue;
    }
    const bool ok = c.await_body(
        [](const std::string& b) { return b.find("\"healthy\":true") != std::string::npos; },
        std::chrono::milliseconds(500));
    if (ok) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return false;
}

}  // namespace

TEST(minted_token_reaches_the_page_and_never_the_key) {
  MockProc mock({"--port", "0", "--slots", "2", "--tokens", "4"});
  REQUIRE(mock.started());
  const std::vector<std::string> args{
      "--port", "0",
      "--backend", "m=http://127.0.0.1:" + std::to_string(mock.port()) + ",slots=2,speed=8",
      "--api-key", "integkey",
      "--status-interval", "0"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);

  // 16 random bytes, printed once. Nothing else in this test knows the value —
  // that is what makes the rest of it a test of the mint rather than of a
  // token the test itself chose.
  const std::string token = minted_token(llmp->log_contents());
  REQUIRE_MSG(token.size() == 32U, "expected a 32-hex minted token, got '" + token + "'");
  REQUIRE_MSG(backends_up(llmp->port(), token, latency(15000)),
              "backend never came UP:\n" + llmp->log_contents());
  {
    // Once, not per request: an operator reading their own log should not have a
    // secret repeated on every line, and a repeated mint would mean the value
    // changed after the page was served.
    const std::string log = llmp->log_contents();
    int occurrences = 0;
    for (size_t at = 0; (at = log.find("dashboard token (read-only", at)) != std::string::npos;
         at += 1)
      ++occurrences;
    CHECK_EQ(occurrences, 1);
  }

  // The document: 200, public, carrying the minted token in its <meta>. The API
  // key must be absent from every byte a browser receives — the page is the
  // thing an operator hands to a browser, and a page that could spend inference
  // is a page that could burn the GPU.
  RawConn doc;
  REQUIRE(doc.connect(llmp->port()));
  REQUIRE(doc.get("/ui"));
  REQUIRE(doc.await_head(latency(5000)));
  CHECK_EQ(doc.status(), 200);
  REQUIRE(doc.await_body([&](const std::string& b) { return b.find("app.js") != std::string::npos; },
                         latency(5000)));
  CHECK_CONTAINS(doc.body(), "content=\"" + token + "\"");
  CHECK_TRUE(doc.body().find("__LLMP_UI_TOKEN__") == std::string::npos);
  CHECK_TRUE(doc.body().find("integkey") == std::string::npos);

  // The assets are fixed bytes: no token, no key, nothing per-request.
  RawConn js;
  REQUIRE(js.connect(llmp->port()));
  REQUIRE(js.get("/ui/app.js"));
  REQUIRE(js.await_complete(latency(5000)));
  CHECK_EQ(js.status(), 200);
  CHECK_TRUE(js.body().find(token) == std::string::npos);
  CHECK_TRUE(js.body().find("integkey") == std::string::npos);

  // Read lane: open to the page's own credential, closed to nobody...
  RawConn anon;
  REQUIRE(anon.connect(llmp->port()));
  REQUIRE(anon.get("/stats"));
  REQUIRE(anon.await_head(latency(5000)));
  CHECK_EQ(anon.status(), 401);

  RawConn read;
  REQUIRE(read.connect(llmp->port()));
  REQUIRE(read.get("/stats", bearer(token)));
  REQUIRE(read.await_complete(latency(5000)));
  CHECK_EQ(read.status(), 200);

  // ...and closed to the page where spending would cost something. The token is
  // a READ credential: it opens /stats and nothing under /v1.
  RawConn spend;
  REQUIRE(spend.connect(llmp->port()));
  REQUIRE(spend.post("/v1/chat/completions", chat_body("token cannot buy tokens", false),
                     bearer(token)));
  REQUIRE(spend.await_head(latency(5000)));
  CHECK_EQ(spend.status(), 401);

  // The key still does its job (so the 401 above is the lane, not a broken
  // server), and /health stays open: a liveness probe cannot be asked to hold
  // a secret.
  RawConn key;
  REQUIRE(key.connect(llmp->port()));
  REQUIRE(key.post("/v1/chat/completions", chat_body("key spends", false), bearer("integkey")));
  REQUIRE(key.await_complete(latency(30000)));
  CHECK_EQ(key.status(), 200);

  RawConn live;
  REQUIRE(live.connect(llmp->port()));
  REQUIRE(live.get("/health"));
  REQUIRE(live.await_complete(latency(5000)));
  CHECK_EQ(live.status(), 200);
}

TEST(stats_counts_the_connections_open_to_llmp) {
  MockProc mock({"--port", "0", "--slots", "2", "--tokens", "60", "--speed", "2"});
  REQUIRE(mock.started());
  const std::vector<std::string> args{
      "--port", "0",
      "--backend", "m=http://127.0.0.1:" + std::to_string(mock.port()) + ",slots=2,speed=2",
      "--status-interval", "0"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);
  REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
              "backend never came UP:\n" + llmp->log_contents());

  // 60 tokens at 2 tok/s: one stream held open for ~30 s. Two connections are
  // demonstrably established while the request runs — the streamed one and the
  // one reading /stats — so a count of 0 means the gauge was never wired (which
  // is exactly the bug this pins: the pull ran, and silently reported nothing).
  RawConn held;
  REQUIRE(held.connect(llmp->port()));
  REQUIRE(held.post("/v1/chat/completions", chat_body("hold the slot", true)));
  REQUIRE(held.await_head(latency(20000)));
  CHECK_EQ(held.status(), 200);

  std::unique_ptr<llmp::http::Client> sc;
  const Value st = http_get_json(stats_client(sc, llmp->port()), "/stats");
  CHECK(st.at("clients_active").as_int(0) >= 2);
  CHECK(st.at("requests_in_flight").as_int(0) >= 1);

  // Closing the caller lowers it: the gauge tracks live connections, not a
  // high-water mark a page would mistake for load that never leaves.
  held.close();
  const auto gone = wait_until(
      [&] {
        return http_get_json(stats_client(sc, llmp->port()), "/stats")
                   .at("clients_active")
                   .as_int(99) <= 1;
      },
      latency(15000));
  CHECK_TRUE(gone);
}

TEST(kv_detail_is_polled_into_the_document) {
  // The KV panel's app-level chain — the health poller writes a cache, the gauge
  // pull copies it into the snapshot, the renderer emits it — is wired in
  // main.cpp, where no unit suite can see it. A llama-server WITH slot reporting
  // must therefore end up on the page, unprompted, because --ui-slots is on by
  // default.
  MockProc mock({"--port", "0", "--slots", "3", "--tokens", "4"});
  REQUIRE(mock.started());
  const std::vector<std::string> args{
      "--port", "0",
      "--backend", "m=http://127.0.0.1:" + std::to_string(mock.port()) + ",slots=3,speed=8",
      "--status-interval", "0", "--ui-slots-interval", "1"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);
  std::unique_ptr<llmp::http::Client> sc;

  // Polled, so the document does not carry rows the instant the process starts:
  // the wait is for the transition, and the state field is what says why it is
  // still empty before that.
  const auto ok = wait_until(
      [&] {
        return http_get_json(stats_client(sc, llmp->port()), "/stats")
            .at("backends")
            .elems()
            .at(0)
            .at("slots_state")
            .as_string() == "ok";
      },
      latency(15000));
  CHECK_TRUE(ok);
  const Value b = http_get_json(stats_client(sc, llmp->port()), "/stats")
                      .at("backends")
                      .elems()
                      .at(0);
  CHECK_TRUE(b.at("slots_age_s").as_double(-9) >= 0.0);  // a read happened
  CHECK(b.at("slots_note").as_string().empty());
  REQUIRE_MSG(b.at("slots_detail").elems().size() == 3, "3 slots, 3 rows");
  CHECK_EQ(b.at("slots_detail").elems().at(0).at("n_ctx").as_int(0), int64_t{4096});
  CHECK_EQ(b.at("slots_detail").elems().at(0).at("id").as_int(-1), int64_t{0});

  // --no-ui-slots: the FIELDS stay, and say why the panel is blank. An absent
  // field is the failure this whole feature exists to avoid — the operator
  // cannot tell "idle fleet" from "old llama-server" from "flag is off".
  std::vector<std::string> off_args{args.begin(), args.end() - 2};  // drop the interval
  off_args.push_back("--no-ui-slots");
  const std::unique_ptr<LmpProc> quiet = std::make_unique<LmpProc>(off_args);
  REQUIRE(quiet->started());
  REQUIRE(quiet->port() != 0);
  REQUIRE_MSG(wait_backends_healthy(quiet->port(), latency(15000)),
              "backend never came UP:\n" + quiet->log_contents());
  sc.reset();  // stats_client() caches: a stale client would query the OTHER server
  const Value q = http_get_json(stats_client(sc, quiet->port()), "/stats")
                      .at("backends")
                      .elems()
                      .at(0);
  CHECK_EQ(q.at("slots_state").as_string(), std::string("off"));
  CHECK_EQ(q.at("slots_age_s").as_double(0), -1.0);
  CHECK_FALSE(q.has("slots_detail"));
}

TEST(kv_backend_with_the_other_vocabulary_is_still_honest) {
  // A llama-server whose /slots predates the cache counters (--slots-shape alt:
  // is_processing + n_prompt_tokens, no state string, no n_cache) is what a live
  // fleet actually answers. Reading only the modern names there produced state
  // "", n_prompt 0 and n_cache unknown for sixteen slots that each held two
  // thirds of a 262k context — a panel of empty bars on the busiest backends.
  // The chain must stay honest on this shape: a derived state, the real prompt
  // count, and n_cache left UNKNOWN rather than invented as 0.
  MockProc mock({"--port", "0", "--slots", "2", "--tokens", "8", "--slots-shape", "alt"});
  REQUIRE(mock.started());
  const std::vector<std::string> args{
      "--port", "0",
      "--backend", "m=http://127.0.0.1:" + std::to_string(mock.port()) + ",slots=2,speed=8",
      "--status-interval", "0", "--ui-slots-interval", "1"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  std::unique_ptr<llmp::http::Client> sc;

  const auto derived = wait_until(
      [&] {
        const Value b = http_get_json(stats_client(sc, llmp->port()), "/stats")
                            .at("backends")
                            .elems()
                            .at(0);
        if (b.at("slots_state").as_string() != "ok") return false;
        const Value rows = b.at("slots_detail");
        return rows.elems().size() == 2 &&
               rows.elems().at(0).at("state").as_string() == "idle";
      },
      latency(15000));
  CHECK_TRUE(derived);
  const Value b = http_get_json(stats_client(sc, llmp->port()), "/stats")
                      .at("backends")
                      .elems()
                      .at(0);
  REQUIRE_MSG(b.at("slots_state").as_string() == "ok",
              "alt vocabulary did not read as supported:\n" + llmp->log_contents());
  REQUIRE(b.at("slots_detail").elems().size() == 2);
  const Value& r0 = b.at("slots_detail").elems().at(0);
  CHECK_EQ(r0.at("state").as_string(), std::string("idle"));  // from is_processing
  CHECK_EQ(r0.at("n_cache").as_int(0), int64_t{-1});          // unknown, not 0 (§3)
  // And the wire must SAY that this state word came from the prefill-phase
  // vocabulary: is_processing only covers prompt processing (measured live:
  // false for an entire 500-token decode), so this "idle" is the field's own
  // word for "not prefilling", and only a reader that knows that can refuse to
  // render a decoding slot as an idle one.
  CHECK_TRUE(r0.has("prefill_only"));
  CHECK_TRUE(r0.at("prefill_only").as_bool(false));

  // And the number that used to be discarded: after a turn the slot's prompt
  // count has to reach the document, or the bar draws empty on a warm slot.
  RawConn c;
  REQUIRE(c.connect(llmp->port()));
  REQUIRE(c.post("/v1/chat/completions", chat_body("alt vocabulary", false)));
  REQUIRE(c.await_complete(latency(15000)));
  const auto warm = wait_until(
      [&] {
        const Value rows = http_get_json(stats_client(sc, llmp->port()), "/stats")
                               .at("backends")
                               .elems()
                               .at(0)
                               .at("slots_detail");
        for (const Value& r : rows.elems())
          if (r.at("n_prompt").as_int(0) > 0) return true;
        return false;
      },
      latency(15000));
  REQUIRE_MSG(warm, "n_prompt_tokens never reached the document:\n" + llmp->log_contents());
}

TEST(no_ui_keeps_the_kv_data_and_drops_only_the_page) {
  // The deliberate coupling decision (llmp-spec §9): --ui-slots feeds /stats,
  // not just the page, and /stats outlives --no-ui ("removes the pretty picture
  // and the push channel, never the data"). So the poller keeps polling and the
  // document keeps its rows; the flag that stops the BACKEND TRAFFIC is
  // --no-ui-slots, one knob with one job. --no-ui overloading it too would hide
  // a polling decision inside a serving flag, and an operator monitoring /stats
  // with curl would lose a panel with nothing in --help saying so.
  MockProc mock({"--port", "0", "--slots", "2", "--tokens", "4"});
  REQUIRE(mock.started());
  const std::vector<std::string> args{
      "--port", "0", "--no-ui",
      "--backend", "m=http://127.0.0.1:" + std::to_string(mock.port()) + ",slots=2,speed=8",
      "--status-interval", "0", "--ui-slots-interval", "1"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);

  RawConn page;
  REQUIRE(page.connect(llmp->port()));
  REQUIRE(page.get("/ui"));
  REQUIRE(page.await_complete(latency(5000)));
  CHECK_EQ(page.status(), 404);

  std::unique_ptr<llmp::http::Client> sc;
  const auto ok = wait_until(
      [&] {
        return http_get_json(stats_client(sc, llmp->port()), "/stats")
            .at("backends")
            .elems()
            .at(0)
            .at("slots_state")
            .as_string() == "ok";
      },
      latency(15000));
  CHECK_TRUE(ok);
  const Value root = http_get_json(stats_client(sc, llmp->port()), "/stats");
  // meta states the polling decision as it actually is, next to meta.ui: the two
  // are independent, and a reader can see that much without reading the source.
  CHECK_FALSE(root.at("meta").at("ui").as_bool(true));
  CHECK_TRUE(root.at("meta").at("ui_slots").as_bool(false));
  CHECK_EQ(root.at("backends").elems().at(0).at("slots_detail").elems().size(),
           size_t{2});
}

int main(int argc, char** argv) {
  resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

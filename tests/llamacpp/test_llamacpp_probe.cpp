// llamacpp suite VI — the idle rate probe's route ladder (v0.5.2, llmp-spec
// §7.1, decision #39's amendment).
//
// What the probe asks is a fact about the BACKEND, and v0.5.1 assumed it:
// the probe POSTed llama.cpp's legacy /completion, and the live fleet's wrapper
// answers that route with 404 (measured 2026-12-12: /completion and
// /v1/completions both `{"error":{"message":"not found"}}`, only
// /v1/chat/completions generates). mockllama has always served all three, so
// every suite that exercised a probe proved the request shape and nothing else.
// These cases pin the four things the ladder has to keep true:
//   - the ladder walks ROUTES, not health: a "no such route" answer advances,
//     anything else (400, 500, no answer at all) is the end of the attempt;
//   - the first route to ANSWER is latched, so a fleet pays the walk once, and
//     a latch that goes stale is re-found rather than trusted;
//   - "no route here at all" latches, and an already-latched backend is never
//     asked again (the measured tier must not spend a probe per interval on a
//     permanent answer);
//   - the DIALECT follows the route (prompt/n_predict, prompt/max_tokens,
//     messages/max_tokens), and with no timings in the reply the wall window is
//     priced by the tokens the box REPORTS — a chat ask is a cap, not a demand.
#include <llmp/test/test.hpp>

#include <memory>
#include <string>

#include "llamacpp_test.hpp"

namespace {

using namespace lltest;
using llmp::llamacpp::Adapter;

// testkit has no CHECK_MSG — the plain CHECK has no message channel, and every
// rate assertion below is worthless without the number that missed.
#define CHECK_MSG(expr, msg) CHECK_EQ_MSG(static_cast<bool>(expr), true, msg)

void require_binary() {
  REQUIRE_MSG(!mtest::g_binary.empty(),
              "mockllama binary not found (set LLMP_MOCKLLAMA)");
}

// The accounting every llama.cpp shape carries under one of two keys: legacy
// /completion says `timing`, every /v1 shape says `timings`, and both name the
// decode window the same way. 16 tok / 200 ms and 32 tok / 400 ms are both
// 80.0 tok/s, exactly, so the assertions below are on the parse, not on float.
const char* kTimingOk = "{\"timing\":{\"predicted_n\":16,\"predicted_ms\":200}}";
const char* kTimingsOk =
    "{\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
    "\"content\":\"tok tok\"}}],\"usage\":{\"completion_tokens\":32},"
    "\"timings\":{\"predicted_n\":32,\"predicted_ms\":400}}";
const char* kNotFound = "{\"error\":{\"type\":\"not_found\",\"message\":\"not found\"}}";

// A backend whose route table is whatever the case says it is: the three
// generation surfaces answer 200 (with the accounting above) or 404 (with the
// wrapper's own sentence). Everything is atomic because the handler runs on the
// server thread while the case flips modes between probes.
struct RouteTable {
  std::atomic<bool> legacy_ok{false};
  std::atomic<bool> v1_completion_ok{false};
  std::atomic<bool> chat_ok{false};
  std::atomic<int> legacy_status{404};   // what /completion answers when not ok
  std::atomic<int> chat_status{404};
  std::atomic<bool> chat_no_timings{false};  // 200 with usage only
};

CannedServer::Handler probe_handler(RouteTable& t) {
  return [&t](const std::string&, const std::string& path) {
    if (path == "/completion")
      return t.legacy_ok.load()
                 ? CannedServer::Resp{200, kTimingOk}
                 : CannedServer::Resp{t.legacy_status.load(), kNotFound};
    if (path == "/v1/completions")
      return t.v1_completion_ok.load()
                 ? CannedServer::Resp{200, kTimingOk}
                 : CannedServer::Resp{404, kNotFound};
    if (path == "/v1/chat/completions") {
      if (!t.chat_ok.load())
        return CannedServer::Resp{t.chat_status.load(), kNotFound};
      return t.chat_no_timings.load()
                 ? CannedServer::Resp{
                       200, "{\"choices\":[],\"usage\":{\"completion_tokens\":4}}"}
                       : CannedServer::Resp{200, kTimingsOk};
    }
    return CannedServer::Resp{404, kNotFound};
  };
}

// One probe on one canned backend. `probe` returns the adapter's verdict and
// leaves the result/error for the case to read.
struct ProbeFixture {
  RouteTable table;
  CannedServer server{probe_handler(table)};
  http::Client client{make_client(server.port())};
  Adapter adapter{1, client};
  Adapter::ProbeResult res;
  std::string err;

  bool probe(int tokens = 32, int wall_ms = 1000) {
    const TimePoint start = TimePoint{};
    const TimePoint end = start + Duration{wall_ms};
    return adapter.probe_decode(tokens, start, end, res, err);
  }
};

// ---------------------------------------------------------------- leg I: stock

TEST(stock_answers_the_legacy_route_and_the_ladder_never_walks) {
  ProbeFixture f;
  f.table.legacy_ok = true;
  REQUIRE(f.server.started());

  REQUIRE_MSG(f.probe(), "probe failed: " + f.err);
  CHECK_EQ(f.res.tps, 80.0);           // 16 tok / 200 ms of the box's OWN timing
  CHECK_EQ(f.res.tokens, int64_t{16});  // not the 32 we asked for
  CHECK_EQ(f.adapter.probe_requests(), uint64_t{1});  // one ask, one POST
  // The cheaper route answered: the other two were never mentioned. A ladder
  // that walked a build it had already measured would put a synthetic chat
  // conversation in a slot for no information.
  CHECK_EQ(f.server.count("POST /v1/completions"), size_t{0});
  CHECK_EQ(f.server.count("POST /v1/chat/completions"), size_t{0});
  CHECK_FALSE(f.adapter.probe_unsupported());

  // The dialect legacy /completion speaks: a raw prompt priced by n_predict,
  // streamed off, and no `model` field (llama.cpp defaults to the loaded model
  // and REJECTS a name it does not know).
  const std::string body = f.server.body_of("/completion");
  CHECK_CONTAINS(body, "\"prompt\":\"rate probe tokens\"");
  CHECK_CONTAINS(body, "\"n_predict\":32");
  CHECK_CONTAINS(body, "\"stream\":false");
  CHECK_EQ(body.find("model"), std::string::npos);
}

// ------------------------------------------------------ leg II: the wrapper IRL

TEST(chat_only_wrapper_is_found_once_and_then_latched) {
  ProbeFixture f;                        // all three routes 404 by default...
  f.table.chat_ok = true;                // ...except the one traffic proves
  REQUIRE(f.server.started());

  REQUIRE_MSG(f.probe(), "probe failed: " + f.err);
  CHECK_EQ(f.res.tps, 80.0);             // timings.predicted_n / predicted_ms
  CHECK_EQ(f.res.tokens, int64_t{32});
  // The walk happened, in cost order, and stopped where the box answered.
  CHECK_EQ(f.server.count("POST /completion "), size_t{1});
  CHECK_EQ(f.server.count("POST /v1/completions"), size_t{1});
  CHECK_EQ(f.server.count("POST /v1/chat/completions"), size_t{1});
  // ONE ask put three requests on the wire, and the ledger says ONE: the number
  // an operator reads is "how often did llmp try to measure this box".
  CHECK_EQ(f.adapter.probe_requests(), uint64_t{1});

  // Each route got the dialect IT speaks. A `prompt` body reaching the chat
  // route (or a `messages` body reaching the legacy one) would fail as a 400
  // the ladder would honestly report — as a probe failure, hiding that the
  // route existed all along.
  const std::string legacy = f.server.body_of("/completion");
  CHECK_CONTAINS(legacy, "\"n_predict\":32");
  CHECK_CONTAINS(legacy, "\"prompt\"");
  const std::string v1 = f.server.body_of("/v1/completions");
  CHECK_CONTAINS(v1, "\"prompt\":\"rate probe tokens\"");
  CHECK_CONTAINS(v1, "\"max_tokens\":32");
  const std::string chat = f.server.body_of("/v1/chat/completions");
  CHECK_CONTAINS(chat, "\"messages\":[{\"role\":\"user\"");
  CHECK_CONTAINS(chat, "\"max_tokens\":32");
  CHECK_EQ(chat.find("\"prompt\""), std::string::npos);

  // Second probe: the latch is the whole point — the answered route first, and
  // nothing else asked. (main.cpp's ticker is the only production caller; the
  // adapter's own latch is what keeps a stale caller honest.)
  const size_t before = f.server.count("POST ");
  REQUIRE_MSG(f.probe(), "latched probe failed: " + f.err);
  CHECK_EQ(f.server.count("POST ") - before, size_t{1});
  CHECK_EQ(f.server.count("POST /v1/chat/completions"), size_t{2});
  CHECK_EQ(f.server.count("POST /completion "), size_t{1});
  CHECK_FALSE(f.adapter.probe_unsupported());
}

TEST(v1_completions_is_the_middle_rung) {
  ProbeFixture f;
  f.table.v1_completion_ok = true;       // a gateway with the modern completion
  REQUIRE(f.server.started());

  REQUIRE_MSG(f.probe(), "probe failed: " + f.err);
  CHECK_EQ(f.res.tps, 80.0);
  CHECK_EQ(f.server.count("POST /completion "), size_t{1});
  CHECK_EQ(f.server.count("POST /v1/completions"), size_t{1});
  // The chat surface is the LAST resort precisely because it costs a parked
  // conversation: a build that answers a completion ask never sees one.
  CHECK_EQ(f.server.count("POST /v1/chat/completions"), size_t{0});
}

// ----------------------------------------------- leg III: what does NOT advance

TEST(a_route_that_exists_and_refuses_ends_the_attempt) {
  ProbeFixture f;
  f.table.legacy_status = 400;           // the route is there; the ask is refused
  REQUIRE(f.server.started());

  CHECK_FALSE(f.probe());
  CHECK_CONTAINS(f.err, "400");
  CHECK_CONTAINS(f.err, "/completion");
  CHECK_CONTAINS(f.err, "not found");    // the box's own sentence, not just a code
  // No re-routing: asking two more dialects would trade a true failure for a
  // different route's answer. And no latch: a 400 is not "no such route".
  CHECK_EQ(f.server.count("POST "), size_t{1});
  CHECK_FALSE(f.adapter.probe_unsupported());

  // 501 IS route-shaped (a surface the build was compiled out of): it advances.
  ProbeFixture g;
  g.table.legacy_status = 501;
  g.table.v1_completion_ok = true;
  REQUIRE_MSG(g.probe(), "ladder did not advance past 501: " + g.err);
  CHECK_EQ(g.server.count("POST /v1/completions"), size_t{1});
}

TEST(a_backend_that_never_answers_costs_one_connection) {
  // Nothing listens on port 9: the probe must not pay --probe-timeout once per
  // candidate route (§8's probe doctrine is per-PROBE, and the whole reason a
  // wedged backend may not multiply its cost).
  http::Client dead = make_client(9);
  Adapter adapter{1, dead};
  Adapter::ProbeResult res;
  std::string err;
  CHECK_FALSE(adapter.probe_decode(32, TimePoint{}, TimePoint{} + Duration{50},
                                   res, err));
  CHECK_EQ(err, std::string("ConnectRefused"));
  CHECK_FALSE(adapter.probe_unsupported());  // health, not routes: ask again later
}

// ------------------------------------------------------------- leg IV: latching

TEST(no_probeable_route_latches_and_is_never_asked_again) {
  ProbeFixture f;                        // every route answers 404
  REQUIRE(f.server.started());

  CHECK_FALSE(f.probe());
  CHECK_CONTAINS(f.err, "no probeable route");
  CHECK_CONTAINS(f.err, "/completion 404");
  CHECK_CONTAINS(f.err, "/v1/completions 404");
  CHECK_CONTAINS(f.err, "/v1/chat/completions 404");  // the whole ladder in the line
  CHECK(f.adapter.probe_unsupported());
  const size_t asked = f.server.count("POST ");
  CHECK_EQ(asked, size_t{3});

  // The latch is the silence: a second call reaches no route at all, and it
  // does not even count as an ask — nothing went to the wire, and `probing`
  // would otherwise grow a request per --probe-interval for a question with a
  // permanent answer. (main.cpp gates on probe_unsupported() before its cadence
  // gate, so production never gets here; the adapter is the belt.)
  CHECK_FALSE(f.probe());
  CHECK_EQ(f.server.count("POST "), asked);
  CHECK_EQ(f.adapter.probe_requests(), uint64_t{1});
  CHECK_CONTAINS(f.err, "no probeable route on this backend");
}

TEST(a_stale_latch_is_refound_rather_than_trusted) {
  ProbeFixture f;
  f.table.chat_ok = true;
  REQUIRE(f.server.started());
  REQUIRE_MSG(f.probe(), "first probe failed: " + f.err);
  CHECK_EQ(f.server.count("POST /v1/chat/completions"), size_t{1});

  // The backend is replaced under llmp by a build that HAS the legacy surface
  // and no longer serves chat. The latched route answers 404 once, the walk
  // re-finds the truth, and the THIRD probe is cheap again: a wrong latch costs
  // one slow probe, never a wrong belief (or a permanently silent probe).
  f.table.chat_ok = false;
  f.table.legacy_ok = true;
  REQUIRE_MSG(f.probe(), "re-found probe failed: " + f.err);
  CHECK_EQ(f.server.count("POST /v1/chat/completions"), size_t{2});
  CHECK_EQ(f.server.count("POST /completion "), size_t{2});
  CHECK_FALSE(f.adapter.probe_unsupported());

  const size_t before = f.server.count("POST ");
  REQUIRE_MSG(f.probe(), "third probe failed: " + f.err);
  CHECK_EQ(f.server.count("POST ") - before, size_t{1});
  CHECK_EQ(f.server.count("POST /completion "), size_t{3});
}

// ------------------------------------------------------------- leg V: the wall

TEST(the_wall_fallback_prices_the_tokens_the_box_reports) {
  ProbeFixture f;
  f.table.chat_ok = true;
  f.table.chat_no_timings = true;        // 200, usage only, no accounting
  REQUIRE(f.server.started());

  // 1 s window, 4 tokens REPORTED decoded (the ask was a cap of 32 and the model
  // met EOS): the rate is 4 tok/s. Assuming the 32 we asked for would overstate
  // the box by 8x, and the belief would then price placement on it.
  REQUIRE_MSG(f.probe(32, 1000), "probe failed: " + f.err);
  CHECK_EQ(f.res.tokens, int64_t{4});
  CHECK_EQ(f.res.tps, 4.0);

  // Nothing reported at all: the ask is the only number there is.
  ProbeFixture g;
  g.table.legacy_ok = true;              // legacy reply carries `timing`
  REQUIRE_MSG(g.probe(16, 1000), "probe failed: " + g.err);
  CHECK_EQ(g.res.tokens, int64_t{16});
  CHECK_EQ(g.res.tps, 80.0);

  // And a degenerate window is a FAILURE, never a division: an infinite rate
  // fused into a belief would place the whole fleet on that box.
  ProbeFixture h;
  h.table.chat_ok = true;
  h.table.chat_no_timings = true;
  CHECK_FALSE(h.probe(32, 0));
  CHECK_CONTAINS(h.err, "degenerate");

  // tokens < 1 is refused before anything reaches the wire.
  ProbeFixture q;
  CHECK_FALSE(q.probe(0, 1000));
  CHECK_CONTAINS(q.err, "at least one token");
  CHECK_EQ(q.server.count("POST "), size_t{0});
}

// ------------------------------------------------------------- leg VI: real box

TEST(the_ladder_works_on_real_builds_in_both_directions) {
  require_binary();

  // mockllama is the stock shape: all three surfaces, so the legacy route
  // answers and the wrapper's dialect is never needed.
  MockProc stock({"--port", "0", "--speed", "40", "--tokens", "8"});
  REQUIRE(stock.started() && stock.port() > 0);
  {
    http::Client c = make_client(stock.port());
    Adapter a{1, c};
    Adapter::ProbeResult res;
    std::string err;
    REQUIRE_MSG(a.probe_decode(8, util::now(), util::now() + Duration{1000}, res, err),
                "stock probe failed: " + err);
    CHECK(res.tps > 0.0);
    CHECK_EQ(a.probe_requests(), uint64_t{1});
  }
  CHECK_EQ(stock.terminate(), 0);

  // The live fleet's shape (v0.5.1's first day): the completion surfaces are
  // gone and only the chat route generates. This is the regression the audit's
  // own probe event exposed — four backends, four `probe ... FAILED (HTTP 404)`
  // lines, forever.
  MockProc wrapper({"--port", "0", "--speed", "40", "--tokens", "8",
                    "--no-completion-endpoint", "--no-v1-completions-endpoint"});
  REQUIRE(wrapper.started() && wrapper.port() > 0);
  {
    http::Client c = make_client(wrapper.port());
    Adapter a{1, c};
    Adapter::ProbeResult res;
    std::string err;
    REQUIRE_MSG(a.probe_decode(8, util::now(), util::now() + Duration{5000}, res, err),
                "chat-route probe failed: " + err);
    CHECK(res.tps > 0.0);
    CHECK(res.tokens > 0);
    CHECK_FALSE(a.probe_unsupported());
    CHECK_EQ(a.probe_requests(), uint64_t{1});   // three routes, one ask

    // The belief's number comes from the box's own decode accounting, so it
    // lands near --speed rather than near the wall clock (which would carry
    // connect + prefill too). --speed 40 with --tokens 8: same order of size.
    const double nominal = 40.0;
    CHECK_MSG(res.tps > nominal / 8.0 && res.tps < nominal * 8.0,
              "probe rate " + std::to_string(res.tps) + " tok/s is not the box's decode rate");

    // Nothing left to latch: a second probe rides the same route.
    REQUIRE_MSG(a.probe_decode(8, util::now(), util::now() + Duration{5000}, res, err),
                "latched chat-route probe failed: " + err);
    CHECK(res.tps > 0.0);
  }
  CHECK_EQ(wrapper.terminate(), 0);
}

}  // namespace

// Custom main (not TEST_MAIN): cases need argv[0] to locate mockllama.
int main(int argc, char** argv) {
  mtest::resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

// proxy §3 acceptance — streaming relay (llmp-spec §8): every SSE event
// passes through verbatim (comment lines, data payloads, [DONE]), mockllama
// token streams arrive complete and in order, and the stats record counts
// the relayed data events.
//
// The two former SPEC-PINNED checks (head-at-receipt timing + event-by-event
// relay) run UNCONDITIONALLY since amendment #22: http::Client::post_stream
// delivers the head via on_head AT RECEIPT — before any chunk_cb — and the
// pipeline relays live (write_head at head, write_chunk per read). The
// buffered relay these tests used to document is gone; the spread + inter-
// event-gap bounds below pin proxy.md §2 step 8 and §3 (<25 ms inter-event).
#include <chrono>
#include <string>
#include <vector>

#include <llmp/core/digest.hpp>
#include <llmp/test/test.hpp>

#include "proxy_test.hpp"

using namespace ptest;

TEST(relay_stream_verbatim_bytes) {
  // Comment events, unicode, [DONE] — the relayed bytes must be IDENTICAL.
  CannedSseBackend backend(
      ": ping\n\n"
      "data: {\"a\":1}\n\n"
      "data: {\"text\":\"caf\\u00e9 \\u4f60\\u597d\"}\n\n"
      ": keepalive t=2\n\n"
      "data: {\"b\":[1,2,3]}\n\n"
      "data: [DONE]\n\n");
  REQUIRE(backend.start());
  ProxyEnv env;
  Cleanup cleanup{.mocks = {}, .env = &env};
  env.add_backend("canned", backend.port(), 1, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  const Sse s = stream_post(c, "/v1/chat/completions", chat_body("stream me", true));
  REQUIRE(s.transport_ok);
  CHECK_EQ(s.status, 200);
  CHECK_EQ(std::string(s.headers.get("Content-Type").value_or("")), "text/event-stream");
  CHECK_EQ(s.raw, backend.body());           // byte-for-byte verbatim
  CHECK_EQ(s.events.size(), 3U);             // data payloads, [DONE] excluded
  CHECK(s.done);                             // [DONE] survived
  cleanup.ok = true;
}

TEST(relay_stream_mockllama_events_in_order) {
  MockProc mock({"--port", "0", "--slots", "2", "--tokens", "6", "--speed", "25",
                 "--control-port", "0"});
  REQUIRE_MSG(mock.started() && mock.port() > 0, "mockllama did not start");
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());
  http::Client ctl = client_for(mock.control_port());
  const int64_t before = state_int(ctl, "requests_total");

  const Sse s = stream_post(c, "/v1/chat/completions", chat_body("hi", true));
  REQUIRE(s.transport_ok);
  CHECK_EQ(s.status, 200);
  CHECK(s.done);
  CHECK_EQ(s.events.size(), 7U);  // 6 token events + usage event

  // Deterministic token text, in order (§2 of mockllama).
  std::string text;
  for (const auto& ev : s.events) {
    auto p = json::parse(ev);
    REQUIRE(std::holds_alternative<json::Value>(p));
    const auto& v = std::get<json::Value>(p);
    const auto content = v.at("choices").at(0).at("delta").at("content");
    if (content.is_string()) text += std::string(content.as_string());
  }
  CHECK_EQ(text, std::string("tok0 tok1 tok2 tok3 tok4 tok5 "));
  CHECK_EQ(state_int(ctl, "requests_total"), before + 2);  // +1 poll +1 chat +1 poll (§2 counting)

  // The completion record counts the relayed data events (§4 stats).
  const auto stats = wait_stats(env, 1);
  CHECK_EQ(json_num(stats, "recent.0.sse_events"), 7);
  CHECK_EQ(json_num(stats, "recent.0.status"), 200);
  cleanup.ok = true;
}

TEST(spec_pinned_stream_head_timing) {
  // SPEC (proxy.md §2 step 8 + §3; http.md §2 amendment #22): the head is
  // relayed AT RECEIPT and events flow event-by-event — arrivals spread over
  // the backend's generation window, and the relay stays within 25 ms of
  // mockllama's EMISSION pace (§3 "inter-chunk latency < 25 ms behind
  // mockllama emission"). The emission baseline is measured in the same run
  // by streaming from the SAME mock directly: mockllama's own pacing jitter
  // (sleep + write overhead, ~10–40 ms/event measured) is not attributed to
  // the relay. Ran env-gated (LLMP_SPEC_PIN) while post_stream returned the
  // head only at completion; amendment #22 implemented → unconditional.
  MockProc mock({"--port", "0", "--slots", "2", "--tokens", "8", "--speed", "10"});
  // ~100 ms between events
  REQUIRE_MSG(mock.started() && mock.port() > 0, "mockllama did not start");
  ProxyEnv env;
  Cleanup cleanup{.mocks = {&mock}, .env = &env};
  env.add_backend("m", mock.port(), 2, 1.0);
  std::string err;
  REQUIRE_MSG(env.start(err), err);
  env.mark_all_healthy();
  auto c = client_for(env.port());

  auto gaps_of = [](const Sse& x) {
    std::vector<long> out;
    for (size_t i = 1; i < x.arrivals.size(); ++i)
      out.push_back(std::chrono::duration_cast<std::chrono::milliseconds>(
                        x.arrivals[i].first - x.arrivals[i - 1].first)
                        .count());
    return out;
  };
  auto max_of = [](const std::vector<long>& v) {
    long m = 0;
    for (const long g : v)
      if (g > m) m = g;
    return m;
  };

  // Baseline: the SAME mock, streamed directly (no proxy) — what the client
  // would see at zero relay delay.
  auto direct_c = client_for(mock.port());
  const Sse direct = stream_post(direct_c, "/v1/chat/completions", chat_body("pace", true));
  REQUIRE(direct.transport_ok);
  CHECK(direct.head_at_receipt);  // #22 holds on a direct stream too
  REQUIRE(direct.arrivals.size() >= 2);
  const std::vector<long> direct_gaps = gaps_of(direct);
  long direct_sum = 0;
  for (const long g : direct_gaps) direct_sum += g;

  const Sse s = stream_post(c, "/v1/chat/completions", chat_body("pace", true));
  REQUIRE(s.transport_ok);
  CHECK_EQ(s.status, 200);
  CHECK(s.head_at_receipt);  // #22: on_head fired BEFORE the first chunk_cb
  // A true relay reads MANY arrivals spread over the stream window; the
  // buffered relay handed the whole body over in ONE burst at return.
  CHECK(s.arrivals.size() >= 2);
  if (s.arrivals.size() >= 2) {
    const auto spread = std::chrono::duration_cast<std::chrono::milliseconds>(
                            s.arrivals.back().first - s.arrivals.front().first)
                            .count();
    // llmp-spec §8: the client sees events spread over the backend's generation
    // window (~700 ms here), not bunched at stream end. Buffered relay → 0.
    // LOWER bound: divided by the test slack (testkit §4) — load never
    // invents spread.
    const long long min_spread = static_cast<long long>(400.0 / llmp::test::slack());
    CHECK(static_cast<long long>(spread) >= min_spread);
    // §3: relayed inter-event latency stays < 25 ms behind the emission
    // baseline (mean AND worst gap). The buffered relay bunched everything
    // at return (spread 0, mean gap 0 with far fewer arrivals), so together
    // with the spread check above this pins the live path.
    const std::vector<long> relayed = gaps_of(s);
    long relayed_sum = 0;
    for (const long g : relayed) relayed_sum += g;
    const double mean_direct = static_cast<double>(direct_sum) /
                               static_cast<double>(direct_gaps.size());
    const double mean_relayed =
        static_cast<double>(relayed_sum) / static_cast<double>(relayed.size());
    CHECK(mean_relayed <= mean_direct + static_cast<double>(latency(25).count()));
    CHECK(max_of(relayed) <= max_of(direct_gaps) + latency(25).count());
  }
  cleanup.ok = true;
}

int main(int argc, char** argv) {
  resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

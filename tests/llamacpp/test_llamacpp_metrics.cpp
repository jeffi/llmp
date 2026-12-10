// llamacpp suite V — GET /metrics (v0.4, --ui-backend-metrics, default OFF).
// What gets pinned: the parse keeps the measured ~1.8 KB core (live+totals+
// conversation_cache) and NOTHING of the ~13 KB of decoration (markers in
// the decoration catch a reader that copies it), the third Unsupported
// witness (Prometheus text) latches, live nulls read as "not said", and the
// cadence is the slow tier: interval-paced, down backends deferred, flag-gated
// so a default build never speaks /metrics at all.
#include <llmp/test/test.hpp>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "llamacpp_test.hpp"

namespace {

using namespace lltest;
using llmp::llamacpp::Adapter;
using llmp::llamacpp::BeMetrics;
using llmp::llamacpp::HealthPoller;
using llmp::llamacpp::MetricsCache;

void require_binary() {
  REQUIRE_MSG(!mtest::g_binary.empty(), "mockllama binary not found (set LLMP_MOCKLLAMA)");
}

// The mason-class capture, trimmed to its decision-relevant fields with the
// decoration's markers kept where the real body keeps the bytes.
const char* kStrataMetrics =
    "{\"engine\":\"llama-server\",\"live\":{\"state\":\"generating\",\"queued\":0,"
    "\"phase\":\"thinking\",\"prompt_tokens\":73371,\"generated\":366,\"max_tokens\":16384,"
    "\"elapsed_s\":9.0,\"tok_s\":38.9,\"parallel\":16,\"running\":1,\"outside_slots\":1,"
    "\"waiting\":0,\"admitting\":0,"
    "\"slots\":[{\"slot\":0,\"state\":\"idle\",\"held_tokens\":73734},"
    "{\"slot\":1,\"state\":\"idle\",\"held_tokens\":208369}]},"
    "\"requests\":[{\"id\":\"__DECORATION_MARKER__req0\"}],"
    "\"conversation_cache\":{\"enabled\":true,\"budget_mib\":8192,\"bytes\":4141546640,"
    "\"evictions\":207,\"parks\":446,\"restores\":86,\"requests\":500,"
    "\"requests_reused\":485,\"reused_tokens\":385970102},"
    "\"requests_kept\":12,\"totals\":{\"since\":1796404722.6,\"requests\":3127,"
    "\"prompt_tokens\":416191488,\"reused\":385970102,\"output_tokens\":2953053,"
    "\"prompt_ms\":7638562.5,\"decode_ms\":78594707.7,\"drafts_offered\":1867424,"
    "\"drafts_accepted\":1229752},"
    "\"hardware\":{\"gpu_util\":91.0},\"hardware_static\":{\"host\":\"__DECORATION_MARKER__\"},"
    "\"history\":{\"tok_s\":[1.0,2.0]},\"time\":1796788595.7}";

// The same endpoint while idle: every per-request live field is NULL — and
// null is "not said", never 0 and never "idle" (the state word itself is the
// only liveness field, and it is present in both shapes).
const char* kStrataIdle =
    "{\"live\":{\"state\":\"idle\",\"queued\":0,\"phase\":null,\"tok_s\":null,"
    "\"parallel\":4,\"running\":0,\"outside_slots\":0,\"waiting\":0,\"admitting\":0},"
    "\"totals\":{\"requests\":1091,\"prompt_tokens\":125657941,\"reused\":122905183,"
    "\"output_tokens\":877611,\"prompt_ms\":3341037.8,\"decode_ms\":28535712.3}}";

const char* kHealthOk = "{\"status\":\"ok\"}";
const char* kModelsEmpty = "{\"object\":\"list\",\"data\":[]}";

// Flippable backend for the cadence legs: metrics_mode drives the /metrics
// answer (0 ok-generating, 1 http 500, 2 404, 3 prometheus-text, 4
// garbage-not-#), health_down the verdict.
struct Flippable {
  std::atomic<int> metrics_mode{0};
  std::atomic<bool> health_down{false};
};

CannedServer::Handler make_handler(Flippable& f) {
  return [&f](const std::string&, const std::string& path) {
    if (path == "/health") {
      return f.health_down.load()
                 ? CannedServer::Resp{503, "{\"error\":\"loading\"}"}
                 : CannedServer::Resp{200, kHealthOk};
    }
    if (path == "/v1/models") return CannedServer::Resp{200, kModelsEmpty};
    if (path == "/metrics") {
      switch (f.metrics_mode.load()) {
        case 1: return CannedServer::Resp{500, "{\"error\":{}}"};
        case 2: return CannedServer::Resp{404, "{\"error\":\"not found\"}"};
        case 3: return CannedServer::Resp{200, "# HELP x metric\n# TYPE x gauge\nx 1\n"};
        case 4: return CannedServer::Resp{200, "not json at all"};
        default:
          return CannedServer::Resp{
              200, "{\"live\":{\"state\":\"generating\",\"queued\":2,\"running\":1,"
                   "\"waiting\":0,\"admitting\":0,\"outside_slots\":0,\"tok_s\":40.0},"
                   "\"totals\":{\"requests\":42,\"prompt_tokens\":100,\"reused\":50,"
                   "\"output_tokens\":7,\"prompt_ms\":10.5,\"decode_ms\":20.5},"
                   "\"conversation_cache\":{\"parks\":3,\"restores\":2,\"evictions\":1,"
                   "\"bytes\":999,\"budget_mib\":512,"
                   "\"requests_reused\":4,\"reused_tokens\":1000}}"};
      }
    }
    return CannedServer::Resp{404, "{}"};
  };
}

}  // namespace

// ------------------------------------------------------------ test_metrics_parse

TEST(test_metrics_parse_strata) {
  CannedServer srv([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, kStrataMetrics};
  });
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  std::string err;
  BeMetrics m;
  REQUIRE(env.ptrs[0]->read_metrics(m, err) == Adapter::MetricsRead::Ok);
  // live, at BACKEND granularity — the fact /slots cannot give.
  CHECK_EQ(m.live_state, std::string("generating"));
  CHECK_EQ(m.live_running, int64_t{1});
  CHECK_EQ(m.live_queued, int64_t{0});
  CHECK_EQ(m.live_outside_slots, int64_t{1});
  CHECK(m.live_tok_s > 38.8 && m.live_tok_s < 39.0);
  // totals: the backend's own monotonic scoreboard.
  CHECK_EQ(m.requests, int64_t{3127});
  CHECK_EQ(m.prompt_tokens, int64_t{416191488});
  CHECK_EQ(m.reused, int64_t{385970102});
  CHECK_EQ(m.output_tokens, int64_t{2953053});
  CHECK(m.prompt_ms > 7638562.4 && m.prompt_ms < 7638562.6);
  CHECK(m.decode_ms > 78594707.6 && m.decode_ms < 78594707.8);
  // conversation cache.
  CHECK_EQ(m.conv_requests_reused, int64_t{485});
  CHECK_EQ(m.conv_reused_tokens, int64_t{385970102});
  CHECK_EQ(m.conv_parks, int64_t{446});
  CHECK_EQ(m.conv_restores, int64_t{86});
  CHECK_EQ(m.conv_evictions, int64_t{207});
  CHECK_EQ(m.conv_bytes, int64_t{4141546640});
  CHECK_EQ(m.conv_budget_mib, int64_t{8192});
  CHECK(m.present());
  // The decoration stays decoration: live.slots[].state (the blind "idle"
  // word) never became a per-slot row, and the markers in requests[]/
  // hardware_static appear nowhere the struct can carry a string.
  CHECK_EQ(m.live_state, std::string("generating"));  // not "idle" from a slot
  CHECK(m.live_state.find("__DECORATION_MARKER__") == std::string::npos);
}

TEST(test_metrics_parse_idle_nulls_are_not_said) {
  // null tok_s is the idle boxes' own answer for a rate they do not have:
  // it must read as "not said" (-1), not as 0.0 — a printed 0.0 tok/s
  // claims a measurement the backend never made.
  CannedServer srv([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, kStrataIdle};
  });
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  std::string err;
  BeMetrics m;
  REQUIRE(env.ptrs[0]->read_metrics(m, err) == Adapter::MetricsRead::Ok);
  CHECK_EQ(m.live_state, std::string("idle"));
  CHECK_EQ(m.live_tok_s, -1.0);
  CHECK_EQ(m.conv_parks, int64_t{-1});   // conversation_cache absent entirely
  CHECK_EQ(m.conv_bytes, int64_t{-1});
  CHECK_EQ(m.requests, int64_t{1091});   // the sections that were present held
  CHECK(m.present());
}

TEST(test_metrics_parse_tolerant) {
  CannedServer empty_obj([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, "{}"};  // honest endpoint, nothing said
  });
  CannedServer wrong_types([](const std::string&, const std::string&) {
    return CannedServer::Resp{200,
        "{\"live\":{\"state\":7,\"queued\":\"two\"},\"totals\":{\"requests\":null}}"};
  });
  CannedServer garbage([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, "not json at all"};
  });
  CannedServer arr([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, "[1,2,3]"};
  });
  REQUIRE(empty_obj.started() && wrong_types.started() && garbage.started() &&
          arr.started());
  PollerEnv env({empty_obj.port(), wrong_types.port(), garbage.port(), arr.port()});
  std::string err;
  BeMetrics m;
  CHECK(env.ptrs[0]->read_metrics(m, err) == Adapter::MetricsRead::Ok);
  CHECK_FALSE(m.present());
  CHECK(!err.empty());   // the note says "carried no known fields"
  CHECK(env.ptrs[1]->read_metrics(m, err) == Adapter::MetricsRead::Ok);
  CHECK_FALSE(m.present());  // wrong-typed = unreported, never 7 and never 2
  // Garbage and non-object bodies are Failed (a fact about the last
  // response). They must NOT latch — unlike '#' — or a one-time blip would
  // silence the panel forever.
  CHECK(env.ptrs[2]->read_metrics(m, err) == Adapter::MetricsRead::Failed);
  CHECK(env.ptrs[3]->read_metrics(m, err) == Adapter::MetricsRead::Failed);
  {
    llmp::http::Client dead_client = make_client(9);
    Adapter dead(llmp::core::BackendId(99), dead_client, nullptr);
    CHECK(dead.read_metrics(m, err) == Adapter::MetricsRead::Failed);
  }
}

TEST(test_metrics_absent_endpoint_latches) {
  CannedServer not_found([](const std::string&, const std::string&) {
    return CannedServer::Resp{404, "{\"error\":\"not found\"}"};
  });
  CannedServer refused([](const std::string&, const std::string&) {
    return CannedServer::Resp{501, "{\"error\":\"no metrics\"}"};
  });
  // The measured 0.1.57 witness (jaguar, 2026-12-10): an older wrapper with no
  // /metrics route answers the Express DEFAULT — a whole HTML page for what
  // the panel must render as one line. The note goes through the shared
  // body_snippet, so /props and /slots error notes get the same treatment.
  CannedServer html([](const std::string&, const std::string&) {
    return CannedServer::Resp{404,
        "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
        "<title>Error</title>\n</head>\n<body>\n<pre>Cannot GET /metrics</pre>\n"
        "</body>\n</html>\n"};
  });
  REQUIRE(not_found.started() && refused.started() && html.started());
  PollerEnv env({not_found.port(), refused.port(), html.port()});
  std::string err;
  BeMetrics m;
  CHECK(env.ptrs[0]->read_metrics(m, err) == Adapter::MetricsRead::Unsupported);
  CHECK(env.ptrs[0]->read_metrics(m, err) == Adapter::MetricsRead::Unsupported);
  CHECK_EQ(not_found.count("GET /metrics"), std::size_t{1});  // latched

  CHECK(env.ptrs[1]->read_metrics(m, err) == Adapter::MetricsRead::Unsupported);
  CHECK_EQ(refused.count("GET /metrics"), std::size_t{1});

  CHECK(env.ptrs[2]->read_metrics(m, err) == Adapter::MetricsRead::Unsupported);
  CHECK_EQ(html.count("GET /metrics"), std::size_t{1});
  // One LINE that says why: the page's own sentence survives, its markup does
  // not, and nothing in it can wrap the dashboard line into a paragraph.
  CHECK_CONTAINS(err, "404");
  CHECK_CONTAINS(err, "Cannot GET /metrics");
  CHECK(err.find('<') == std::string::npos);
  CHECK(err.find('\n') == std::string::npos);
  CHECK(err.size() < 180);
}

TEST(test_metrics_prometheus_text_latches) {
  // The third "will never answer" witness, and the reason 404/501 alone do
  // not cover /metrics: a stock llama.cpp built --metrics answers this route
  // in PROMETHEUS TEXT (200, '#'-first body, text/plain). CannedServer
  // cannot rewrite Content-Type (it answers every body as JSON), which
  // leaves the body's '#' first character — the format's own first line —
  // as the witness under test; the declared-text branch is the same latch
  // reached by the other tell.
  CannedServer prom([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, "# HELP llama_prompt_tokens_total ...\n"
                                   "# TYPE llama_prompt_tokens_total counter\n"
                                   "llama_prompt_tokens_total 12345\n"};
  });
  REQUIRE(prom.started());
  PollerEnv env({prom.port()});
  std::string err;
  BeMetrics m;
  CHECK(env.ptrs[0]->read_metrics(m, err) == Adapter::MetricsRead::Unsupported);
  CHECK_CONTAINS(err, "Prometheus");
  CHECK(env.ptrs[0]->read_metrics(m, err) == Adapter::MetricsRead::Unsupported);
  CHECK_EQ(prom.count("GET /metrics"), std::size_t{1});
}

TEST(test_metrics_500_never_latches) {
  CannedServer srv([](const std::string&, const std::string& path) {
    if (path == "/metrics") return CannedServer::Resp{500, "{\"error\":{}}"};
    return CannedServer::Resp{200, "{}"};
  });
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  std::string err;
  BeMetrics m;
  CHECK(env.ptrs[0]->read_metrics(m, err) == Adapter::MetricsRead::Failed);
  CHECK(env.ptrs[0]->read_metrics(m, err) == Adapter::MetricsRead::Failed);
  CHECK_EQ(srv.count("GET /metrics"), std::size_t{2});
}

// ---------------------------------------------------------- test_metrics_cadence

TEST(test_metrics_off_is_silent_on_is_cadenced) {
  // DEFAULT OFF is the headline: a wired cache with the flag off must not
  // produce ONE byte of /metrics traffic — the fleet pays only when asked.
  // Then the slow tier: interval-paced, nothing between intervals.
  Flippable f;
  CannedServer srv(make_handler(f));
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  env.opts.health_interval = Duration{1000};
  env.opts.offline_probe_interval = Duration{1000};
  env.opts.ui_backend_metrics = false;  // the default, restated
  HealthPoller poller(env.ptrs, *env.router, env.models, env.opts);
  MetricsCache cache;
  poller.set_metrics_cache(&cache);

  poller.tick(t_at(0));
  poller.tick(t_at(10));
  CHECK_EQ(srv.count("GET /metrics"), std::size_t{0});  // flag off: silence
  CHECK(cache.get("b1").state == MetricsCache::State::Pending);  // unwritten:
                                                                 // the app-side
                                                                 // "off" word is
                                                                 // flag-derived

  env.opts.ui_backend_metrics = true;  // same wiring, flag on
  env.opts.ui_backend_metrics_interval = Duration{10};  // fake-ms clock
  HealthPoller on(env.ptrs, *env.router, env.models, env.opts);
  on.set_metrics_cache(&cache);
  on.tick(t_at(0));                     // first due ⇒ read (due-at-zero)
  CHECK_EQ(srv.count("GET /metrics"), std::size_t{1});
  const MetricsCache::Entry e = cache.get("b1");
  CHECK(e.state == MetricsCache::State::Ok);
  CHECK_EQ(e.metrics.live_state, std::string("generating"));
  CHECK_EQ(e.metrics.live_queued, int64_t{2});
  on.tick(t_at(9));                     // interval is 10 fake-ms
  CHECK_EQ(srv.count("GET /metrics"), std::size_t{1});
  on.tick(t_at(10));
  CHECK_EQ(srv.count("GET /metrics"), std::size_t{2});
}

TEST(test_metrics_down_defers_and_resumes) {
  // Fake-ms timings: health every 500, metrics every 500, offline re-probe
  // every 500 — so every tick is a probe tick and the metrics cadence is
  // pinned against the HEALTH verdict, not the clock.
  Flippable f;
  CannedServer srv(make_handler(f));
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  env.opts.health_interval = Duration{500};
  env.opts.offline_probe_interval = Duration{500};
  env.opts.ui_backend_metrics = true;
  env.opts.ui_backend_metrics_interval = Duration{500};
  HealthPoller poller(env.ptrs, *env.router, env.models, env.opts);
  MetricsCache cache;
  poller.set_metrics_cache(&cache);

  poller.tick(t_at(0));
  CHECK_EQ(srv.count("GET /metrics"), std::size_t{1});

  f.health_down.store(true);
  poller.tick(t_at(500));   // probe fails → Unhealthy; metrics DEFERRED
  poller.tick(t_at(1000));  // offline probe still fails; still no traffic
  CHECK_EQ(srv.count("GET /metrics"), std::size_t{1});
  CHECK(cache.get("b1").metrics.live_state == "generating");  // last good kept

  f.health_down.store(false);
  poller.tick(t_at(2000));  // recovery probe (offline cadence) → healthy ⇒ polled
  CHECK_EQ(srv.count("GET /metrics"), std::size_t{2});
  CHECK(cache.get("b1").at == t_at(2000));
}

TEST(test_metrics_failed_keeps_last_good_read) {
  Flippable f;
  CannedServer srv(make_handler(f));
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  env.opts.health_interval = Duration{1000};
  env.opts.ui_backend_metrics = true;
  env.opts.ui_backend_metrics_interval = Duration{10};
  HealthPoller poller(env.ptrs, *env.router, env.models, env.opts);
  MetricsCache cache;
  poller.set_metrics_cache(&cache);

  poller.tick(t_at(0));
  CHECK(cache.get("b1").metrics.requests == 42);

  f.metrics_mode.store(1);   // /metrics starts answering 500
  poller.tick(t_at(10));
  const MetricsCache::Entry e = cache.get("b1");
  CHECK(e.state == MetricsCache::State::Unavailable);
  CHECK(!e.note.empty());
  CHECK_EQ(e.metrics.requests, int64_t{42});  // the scoreboard did not reset
  CHECK_EQ(e.at, t_at(0));                    // with its real age
}

TEST(test_metrics_unsupported_latches_in_poller) {
  Flippable f;
  f.metrics_mode.store(3);   // Prometheus text
  CannedServer srv(make_handler(f));
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  env.opts.health_interval = Duration{1000};
  env.opts.ui_backend_metrics = true;
  env.opts.ui_backend_metrics_interval = Duration{10};
  HealthPoller poller(env.ptrs, *env.router, env.models, env.opts);
  MetricsCache cache;
  poller.set_metrics_cache(&cache);

  poller.tick(t_at(0));
  poller.tick(t_at(10));
  poller.tick(t_at(20));
  CHECK_EQ(srv.count("GET /metrics"), std::size_t{1});  // once, ever
  const MetricsCache::Entry e = cache.get("b1");
  CHECK(e.state == MetricsCache::State::Unsupported);
  CHECK_CONTAINS(e.note, "Prometheus");
}

TEST(test_metrics_trust_mode_polls) {
  Flippable f;
  CannedServer srv(make_handler(f));
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  env.opts.health_interval = Duration{0};  // trust mode
  env.opts.ui_backend_metrics = true;
  env.opts.ui_backend_metrics_interval = Duration{10};
  HealthPoller poller(env.ptrs, *env.router, env.models, env.opts);
  MetricsCache cache;
  poller.set_metrics_cache(&cache);
  poller.tick(t_at(0));
  CHECK_EQ(srv.count("GET /health"), std::size_t{0});
  CHECK_EQ(srv.count("GET /metrics"), std::size_t{1});
  CHECK(cache.get("b1").state == MetricsCache::State::Ok);
}

TEST(test_metrics_no_cache_no_traffic) {
  Flippable f;
  CannedServer srv(make_handler(f));
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  env.opts.health_interval = Duration{1000};
  env.opts.ui_backend_metrics = true;   // flag on, nowhere to put the answer
  HealthPoller poller(env.ptrs, *env.router, env.models, env.opts);
  poller.tick(t_at(0));
  poller.tick(t_at(100));
  CHECK_EQ(srv.count("GET /metrics"), std::size_t{0});
}

// -------------------------------------------------------------- test_metrics_live

TEST(test_metrics_live_mockllama) {
  // The captured vendor document at its cost profile, replayed by the real
  // binary and parsed by the real probe path. The decoration markers ride in
  // the wire body (requests[], hardware_static) and in NO BeMetrics field.
  require_binary();
  MockProc m({"--port", "0", "--metrics-shape", "strata", "--metrics-state",
              "generating", "--metrics-running", "1", "--metrics-tok-s", "38.9",
              "--metrics-reused", "978000", "--metrics-prompt-tokens", "1000000"});
  REQUIRE(m.started() && m.port() > 0);
  PollerEnv env({m.port()});
  std::string err;
  BeMetrics mm;
  REQUIRE(env.ptrs[0]->read_metrics(mm, err) == Adapter::MetricsRead::Ok);
  CHECK_EQ(mm.live_state, std::string("generating"));
  CHECK_EQ(mm.live_running, int64_t{1});
  CHECK(mm.live_tok_s > 38.8 && mm.live_tok_s < 39.0);
  CHECK_EQ(mm.reused, int64_t{978000});
  CHECK_EQ(mm.prompt_tokens, int64_t{1000000});
  CHECK_EQ(mm.conv_parks, int64_t{90});
  CHECK(mm.present());
  CHECK_EQ(m.terminate(), 0);

  // The two stock realities: no route (404) and Prometheus text — both
  // Unsupported, both latched, one request each.
  MockProc none({"--port", "0"});  // --metrics-shape defaults to none
  REQUIRE(none.started() && none.port() > 0);
  PollerEnv env2({none.port()});
  BeMetrics m2;
  CHECK(env2.ptrs[0]->read_metrics(m2, err) == Adapter::MetricsRead::Unsupported);
  CHECK(env2.ptrs[0]->read_metrics(m2, err) == Adapter::MetricsRead::Unsupported);
  CHECK_EQ(none.terminate(), 0);

  MockProc prom({"--port", "0", "--metrics-shape", "prometheus"});
  REQUIRE(prom.started() && prom.port() > 0);
  PollerEnv env3({prom.port()});
  BeMetrics m3;
  CHECK(env3.ptrs[0]->read_metrics(m3, err) == Adapter::MetricsRead::Unsupported);
  CHECK(env3.ptrs[0]->read_metrics(m3, err) == Adapter::MetricsRead::Unsupported);
  CHECK_EQ(prom.terminate(), 0);
}

// Custom main (not TEST_MAIN): cases need argv[0] to locate mockllama.
int main(int argc, char** argv) {
  mtest::resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

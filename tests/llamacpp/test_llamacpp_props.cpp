// llamacpp suite IV — GET /props (v0.4, backend identity). Three things get
// pinned here: the TOLERANT parse of a NON-standard document (the live fleet's
// /props is a rewritten wrapper's; stock llama.cpp has no route at all), the
// ONE-fetch-per-healthy-epoch cadence (restart re-asks, uptime does not), and
// what the slot-count disagreement does NOT do (the config's `slots=N` versus
// the process's own `total_slots` is a number the card prints — since v0.4.1 it
// alerts on nothing, and that stays true across every transition).
// Golden payloads run on the scripted CannedServer (the real http::Client::probe
// talks to it, llamacpp §4); the live leg replays the captured Strata shape
// through mockllama --props-shape strata.
#include <llmp/test/test.hpp>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "llamacpp_test.hpp"

namespace {

using namespace lltest;
using llmp::llamacpp::Adapter;
using llmp::llamacpp::HealthPoller;
using llmp::llamacpp::Props;
using llmp::llamacpp::PropsCache;

void require_binary() {
  REQUIRE_MSG(!mtest::g_binary.empty(), "mockllama binary not found (set LLMP_MOCKLLAMA)");
}

// The shape captured verbatim from the live fleet (measured 2026-12-08):
// an operationally useful core of ~600 B wrapped in a chat_template that is
// 94% of the body. The marker inside the template catches any reader that
// copies decoration out of the document.
const char* kStrataProps =
    "{\"default_generation_settings\":{\"n_ctx\":262144,"
    "\"params\":{\"temperature\":1.0,\"top_k\":20}},"
    "\"total_slots\":16,\"model_alias\":\"qwen3.8-flash-next-ud-q4_k_xl\","
    "\"chat_template\":\"__CHAT_TEMPLATE_MARKER__"
    "xxxx\",\"chat_template_caps\":{\"supports_tools\":true},"
    "\"modalities\":{\"vision\":true},\"models_autoload\":true,"
    "\"is_sleeping\":false,"
    "\"model_path\":\"/var/lib/llama/models/unsloth/Qwen3.8.gguf\","
    "\"build_info\":\"Strata 0.1.57\"}";

const char* kHealthOk = "{\"status\":\"ok\"}";
const char* kModelsEmpty = "{\"object\":\"list\",\"data\":[]}";

// A backend whose /props answer and /health verdict can be flipped between
// ticks: modes drive both from atomics (props_ok / props_500 / props_404 /
// health_down are the transitions the poller schedule test needs). Everything
// the handler thread reads is atomic or const: writes happen between the
// main thread's ticks, but the latch is cheap enough to be honest anyway.
struct Flippable {
  std::atomic<int> props_mode{0};         // 0 ok, 1 http 500, 2 404, 3 {}
  std::atomic<bool> health_down{false};
  std::atomic<int64_t> total_slots{1};    // the identity document's number
};

CannedServer::Handler make_handler(Flippable& f) {
  return [&f](const std::string&, const std::string& path) {
    if (path == "/health") {
      return f.health_down.load()
                 ? CannedServer::Resp{503, "{\"error\":\"loading\"}"}
                 : CannedServer::Resp{200, kHealthOk};
    }
    if (path == "/v1/models") return CannedServer::Resp{200, kModelsEmpty};
    if (path == "/props") {
      switch (f.props_mode.load()) {
        case 1: return CannedServer::Resp{500, "{\"error\":{\"message\":\"boom\"}}"};
        case 2: return CannedServer::Resp{404, "{\"error\":{\"message\":\"not found\"}}"};
        case 3: return CannedServer::Resp{200, "{}"};
        default:
          return CannedServer::Resp{
              200, std::string("{\"build_info\":\"Strata-mock 0.1.69\",\"total_slots\":") +
                       std::to_string(f.total_slots.load()) + ",\"model_alias\":\"m\"}"};
      }
    }
    return CannedServer::Resp{404, "{}"};
  };
}

}  // namespace

// --------------------------------------------------------------- test_props_parse

TEST(test_props_parse_strata) {
  CannedServer srv([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, kStrataProps};
  });
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  std::string err;
  Props p;
  REQUIRE(env.ptrs[0]->read_props(p, err) == Adapter::PropsRead::Ok);
  CHECK_EQ(p.build_info, std::string("Strata 0.1.57"));
  CHECK_EQ(p.model_alias, std::string("qwen3.8-flash-next-ud-q4_k_xl"));
  CHECK_EQ(p.total_slots, int64_t{16});
  CHECK_EQ(p.n_ctx, int64_t{262144});   // read from the NESTED defaults
  CHECK(p.vision);
  CHECK_FALSE(p.sleeping);
  CHECK(p.present());
  // The 94% is decoration: chat_template never leaves the parse. The struct
  // cannot hold it by shape; this pins the fields the template could have
  // been mistaken FOR.
  CHECK(p.build_info.find("__CHAT_TEMPLATE_MARKER__") == std::string::npos);
  CHECK(p.model_alias.find("__CHAT_TEMPLATE_MARKER__") == std::string::npos);
}

TEST(test_props_parse_stock) {
  // Stock llama-server (and mockllama's default): flat n_ctx, no total_slots,
  // no model_alias. n_ctx reads from the flat field; the rest stay "not said".
  CannedServer srv([](const std::string&, const std::string&) {
    return CannedServer::Resp{200,
        "{\"build_info\":\"b1234\",\"model_path\":\"m.gguf\",\"n_ctx\":4096,"
        "\"webui\":false}"};
  });
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  std::string err;
  Props p;
  REQUIRE(env.ptrs[0]->read_props(p, err) == Adapter::PropsRead::Ok);
  CHECK_EQ(p.build_info, std::string("b1234"));
  CHECK_EQ(p.n_ctx, int64_t{4096});     // flat spelling, one branch down
  CHECK_EQ(p.total_slots, int64_t{-1});  // unreported, never 0
  CHECK_EQ(p.model_alias, std::string(""));
  CHECK_FALSE(p.vision);
  CHECK(p.present());
}

TEST(test_props_parse_tolerant) {
  // Absent fields keep sentinels; WRONG-TYPED fields do not poison the read
  // either — a vendor that answers total_slots:"four" gets "not said", the
  // same outcome as silence, and still Ok (the endpoint answered honestly).
  CannedServer wrong_types([](const std::string&, const std::string&) {
    return CannedServer::Resp{200,
        "{\"total_slots\":\"four\",\"model_alias\":7,\"build_info\":null,"
        "\"modalities\":{\"vision\":\"yes\"},"
        "\"default_generation_settings\":{\"n_ctx\":\"big\"}}"};
  });
  REQUIRE(wrong_types.started());
  PollerEnv env({wrong_types.port()});
  std::string err;
  Props p;
  REQUIRE(env.ptrs[0]->read_props(p, err) == Adapter::PropsRead::Ok);
  CHECK_EQ(p.total_slots, int64_t{-1});
  CHECK_EQ(p.model_alias, std::string(""));
  CHECK_EQ(p.build_info, std::string(""));
  CHECK_EQ(p.n_ctx, int64_t{-1});
  CHECK_FALSE(p.vision);
  CHECK_FALSE(p.present());   // nothing readable: the panel says "said nothing"

  // 200 + object + nothing we read: still Ok (the endpoint exists), with an
  // err string explaining the emptiness for the panel note.
  CannedServer empty_obj([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, "{}"};
  });
  REQUIRE(empty_obj.started());
  PollerEnv env2({empty_obj.port()});
  Props p2;
  REQUIRE(env2.ptrs[0]->read_props(p2, err) == Adapter::PropsRead::Ok);
  CHECK_FALSE(p2.present());
  CHECK(!err.empty());

  // Garbage: unparsable, and JSON that is not an object — both Failed.
  CannedServer garbage([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, "not json at all"};
  });
  CannedServer arr([](const std::string&, const std::string&) {
    return CannedServer::Resp{200, "[1,2,3]"};
  });
  REQUIRE(garbage.started() && arr.started());
  PollerEnv env3({garbage.port(), arr.port()});
  Props p3;
  CHECK(env3.ptrs[0]->read_props(p3, err) == Adapter::PropsRead::Failed);
  CHECK(env3.ptrs[1]->read_props(p3, err) == Adapter::PropsRead::Failed);

  // A transport failure is Failed (fact about right now), NOT Unsupported
  // (fact about the backend) — the two must not share a code path.
  {
    llmp::http::Client dead_client = make_client(9);  // nothing listens
    Adapter dead(llmp::core::BackendId(99), dead_client, nullptr);
    Props p4;
    CHECK(dead.read_props(p4, err) == Adapter::PropsRead::Failed);
  }
}

TEST(test_props_absent_endpoint_latches) {
  // 404: stock llama.cpp has no route. 501: a server that knows and refuses.
  // Both latch — one HTTP transaction EVER, and the panel's word is
  // "unsupported", not a timeout forever after.
  CannedServer not_found([](const std::string&, const std::string&) {
    return CannedServer::Resp{404, "{\"error\":{\"message\":\"not found\"}}"};
  });
  CannedServer refused([](const std::string&, const std::string&) {
    return CannedServer::Resp{501, "{\"error\":{\"message\":\"no props\"}}"};
  });
  REQUIRE(not_found.started() && refused.started());
  PollerEnv env({not_found.port(), refused.port()});
  std::string err;
  Props p;
  CHECK(env.ptrs[0]->read_props(p, err) == Adapter::PropsRead::Unsupported);
  CHECK_EQ(not_found.count("GET /props"), std::size_t{1});
  CHECK(env.ptrs[0]->read_props(p, err) == Adapter::PropsRead::Unsupported);
  CHECK(env.ptrs[0]->read_props(p, err) == Adapter::PropsRead::Unsupported);
  CHECK_EQ(not_found.count("GET /props"), std::size_t{1});  // latched: no retry

  CHECK(env.ptrs[1]->read_props(p, err) == Adapter::PropsRead::Unsupported);
  CHECK_EQ(refused.count("GET /props"), std::size_t{1});
  CHECK(env.ptrs[1]->read_props(p, err) == Adapter::PropsRead::Unsupported);
  CHECK_EQ(refused.count("GET /props"), std::size_t{1});
}

TEST(test_props_500_is_failed_not_unsupported) {
  // A flaky endpoint must not latch: 500 now says nothing about whether the
  // route exists, and tomorrow it may answer.
  CannedServer srv([](const std::string&, const std::string& path) {
    if (path == "/props") return CannedServer::Resp{500, "{\"error\":{}}"};
    return CannedServer::Resp{200, "{}"};
  });
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  std::string err;
  Props p;
  CHECK(env.ptrs[0]->read_props(p, err) == Adapter::PropsRead::Failed);
  CHECK(env.ptrs[0]->read_props(p, err) == Adapter::PropsRead::Failed);
  CHECK_EQ(srv.count("GET /props"), std::size_t{2});  // never latched
}

// ---------------------------------------------------------- test_props_cadence

TEST(test_props_fetched_once_per_healthy_epoch) {
  // One fetch at first health; NOTHING more while healthy at any number of
  // ticks (the facts are static; a steady poll is the 1 MB/day of identity
  // nobody needs twice); the fetch is re-armed by a down→up transition
  // (restart can change every field) and DEFERRED, not consumed, while down.
  Flippable f;
  CannedServer srv(make_handler(f));
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  env.opts.health_interval = Duration{1000};
  env.opts.offline_probe_interval = Duration{1000};
  HealthPoller poller(env.ptrs, *env.router, env.models, env.opts);
  PropsCache cache;
  poller.set_props_cache(&cache);

  poller.tick(t_at(0));      // first probe: healthy → the epoch's fetch
  CHECK_EQ(srv.count("GET /props"), std::size_t{1});
  PropsCache::Entry e = cache.get("b1");
  CHECK(e.state == PropsCache::State::Ok);
  CHECK_EQ(e.at, t_at(0));
  CHECK_EQ(e.props.total_slots, int64_t{1});
  CHECK_EQ(env.sink.count_alert("slot_count_mismatch"), std::size_t{0});

  poller.tick(t_at(100));    // healthy, no due work: silent
  poller.tick(t_at(500));
  poller.tick(t_at(900));
  CHECK_EQ(srv.count("GET /props"), std::size_t{1});

  f.health_down.store(true);
  poller.tick(t_at(1000));   // probe fails → Unhealthy; no props traffic to a
  CHECK_EQ(srv.count("GET /props"), std::size_t{1});  // down backend (deferred)
  poller.tick(t_at(1100));
  CHECK_EQ(srv.count("GET /props"), std::size_t{1});

  f.health_down.store(false);
  poller.tick(t_at(2000));   // recovery probe: healthy again → re-fetch
  CHECK_EQ(srv.count("GET /props"), std::size_t{2});
  e = cache.get("b1");
  CHECK(e.state == PropsCache::State::Ok);
  CHECK_EQ(e.at, t_at(2000));

  // An EMPTY but honest answer consumes the epoch too: an endpoint that
  // returns {} would otherwise be re-read every 100 ms forever.
  f.props_mode.store(3);
  f.health_down.store(true);
  poller.tick(t_at(3000));
  f.health_down.store(false);
  poller.tick(t_at(4000));
  CHECK_EQ(srv.count("GET /props"), std::size_t{3});
  e = cache.get("b1");
  CHECK(e.state == PropsCache::State::Ok);
  CHECK_FALSE(e.props.present());
}

TEST(test_props_trust_mode_fetches_without_probing) {
  // --health-interval 0: backends are trusted Healthy once, /health is never
  // probed — and identity still arrives, exactly once, in that same tick.
  Flippable f;
  CannedServer srv(make_handler(f));
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  env.opts.health_interval = Duration{0};
  HealthPoller poller(env.ptrs, *env.router, env.models, env.opts);
  PropsCache cache;
  poller.set_props_cache(&cache);

  poller.tick(t_at(0));
  poller.tick(t_at(10000));
  CHECK_EQ(srv.count("GET /health"), std::size_t{0});   // trust mode: silent
  CHECK_EQ(srv.count("GET /props"), std::size_t{1});    // identity: once
  CHECK(cache.get("b1").state == PropsCache::State::Ok);
}

TEST(test_props_failed_keeps_last_good_read) {
  // A Failed epoch keeps the previous answer with its REAL age: "which build
  // is this" is better answered from a dated memory than from nothing, and
  // SlotsCache set that precedent for the same failure shape.
  Flippable f;
  CannedServer srv(make_handler(f));
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  env.opts.health_interval = Duration{1000};
  env.opts.offline_probe_interval = Duration{1000};
  HealthPoller poller(env.ptrs, *env.router, env.models, env.opts);
  PropsCache cache;
  poller.set_props_cache(&cache);

  poller.tick(t_at(0));
  CHECK(cache.get("b1").props.build_info == "Strata-mock 0.1.69");

  f.props_mode.store(1);        // /props starts answering 500…
  f.health_down.store(true);
  poller.tick(t_at(1000));      // …while the backend goes down (fetch deferred)
  f.health_down.store(false);
  poller.tick(t_at(2000));      // recovery → fetch → Failed

  const PropsCache::Entry e = cache.get("b1");
  CHECK(e.state == PropsCache::State::Unavailable);
  CHECK(!e.note.empty());                     // the panel gets the reason
  CHECK_EQ(e.props.build_info, std::string("Strata-mock 0.1.69"));  // last good
  CHECK_EQ(e.at, t_at(0));                    // its REAL age, not the failed poll
}

TEST(test_props_no_cache_no_traffic) {
  // The NOT-WIRED-UNLESS-SET contract: a poller without a cache never speaks
  // /props — every pre-v0.4 caller keeps its exact wire behavior.
  Flippable f;
  CannedServer srv(make_handler(f));
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  env.opts.health_interval = Duration{1000};
  HealthPoller poller(env.ptrs, *env.router, env.models, env.opts);
  poller.tick(t_at(0));
  poller.tick(t_at(1000));
  CHECK_EQ(srv.count("GET /props"), std::size_t{0});
}

// ------------------------------------------------------------ test_props_alert

TEST(test_props_slot_mismatch_is_a_card_fact_not_an_alert) {
  // The config grants slots=1 (PollerEnv default); the process reports
  // total_slots=4 — the exact case that used to raise
  // EvAlert{slot_count_mismatch} once per transition into disagreement. v0.4.1
  // retired it: a backend started with more `-np` than llmp is told to use is
  // very often deliberate (cap admission, keep the extra slots for cache
  // warmth), so the alert fired on every restart of a fleet that was exactly as
  // intended, while the number itself is printed on the card. What is pinned is
  // therefore that the transitions walk WITHOUT ever producing the code — gone,
  // not merely quiet today — and that the read keeps carrying the fact the
  // dashboard renders and health stays a stranger to it.
  Flippable f;
  f.total_slots.store(4);
  CannedServer srv(make_handler(f));
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  env.opts.health_interval = Duration{1000};
  env.opts.offline_probe_interval = Duration{1000};
  HealthPoller poller(env.ptrs, *env.router, env.models, env.opts);
  PropsCache cache;
  poller.set_props_cache(&cache);

  poller.tick(t_at(0));
  const PropsCache::Entry e = cache.get("b1");
  CHECK(e.state == PropsCache::State::Ok);
  CHECK_EQ(e.props.total_slots, int64_t{4});  // the number the card prints
  CHECK(env.healthy(1, t_at(0)));             // and never a health fact
  CHECK_EQ(env.sink.count_alert("slot_count_mismatch"), std::size_t{0});

  // Down→up asks again, because a restart can change the number — a NEW
  // disagreement on a different value, still silent, still routing-neutral.
  f.health_down.store(true);
  poller.tick(t_at(1000));
  f.health_down.store(false);
  f.total_slots.store(8);
  poller.tick(t_at(2000));
  CHECK_EQ(cache.get("b1").props.total_slots, int64_t{8});
  CHECK_EQ(env.sink.count_alert("slot_count_mismatch"), std::size_t{0});
  CHECK(env.healthy(1, t_at(2000)));
}

TEST(test_props_unsupported_never_alerts) {
  // A stock server with no /props is not a mismatch either: no total_slots, so
  // the comparison has no operand. The state says `unsupported` with its note,
  // and no alert of any kind is emitted.
  Flippable f;
  f.props_mode.store(2);  // 404
  CannedServer srv(make_handler(f));
  REQUIRE(srv.started());
  PollerEnv env({srv.port()});
  env.opts.health_interval = Duration{1000};
  HealthPoller poller(env.ptrs, *env.router, env.models, env.opts);
  PropsCache cache;
  poller.set_props_cache(&cache);

  poller.tick(t_at(0));
  poller.tick(t_at(1000));
  CHECK_EQ(srv.count("GET /props"), std::size_t{1});  // latched by the adapter
  const PropsCache::Entry e = cache.get("b1");
  CHECK(e.state == PropsCache::State::Unsupported);
  CHECK(!e.note.empty());
  CHECK(e.at == llmp::util::TimePoint{});  // never read: nothing to date
  CHECK_EQ(env.sink.count_alert("slot_count_mismatch"), std::size_t{0});
}

// ------------------------------------------------------------- test_props_live

TEST(test_props_live_mockllama) {
  // The captured Strata shape replayed by the real binary: this is the exact
  // byte stream the fleet answers (down to the 10 KB template), parsed by the
  // real probe path.
  require_binary();
  MockProc m({"--port", "0", "--props-shape", "strata", "--props-total-slots",
              "4", "--props-build", "Strata-mock 0.1.69"});
  REQUIRE(m.started() && m.port() > 0);
  PollerEnv env({m.port()});
  std::string err;
  Props p;
  REQUIRE(env.ptrs[0]->read_props(p, err) == Adapter::PropsRead::Ok);
  CHECK_EQ(p.build_info, std::string("Strata-mock 0.1.69"));
  CHECK_EQ(p.model_alias, std::string("mock-model"));
  CHECK_EQ(p.total_slots, int64_t{4});
  CHECK_EQ(p.n_ctx, int64_t{4096});
  CHECK(p.vision);
  CHECK_FALSE(p.sleeping);
  CHECK_EQ(m.terminate(), 0);

  // Stock reality: --no-props-endpoint answers 404 and the read latches
  // Unsupported — the honest answer for every vanilla llama-server.
  MockProc stock({"--port", "0", "--no-props-endpoint"});
  REQUIRE(stock.started() && stock.port() > 0);
  PollerEnv env2({stock.port()});
  Props p2;
  CHECK(env2.ptrs[0]->read_props(p2, err) == Adapter::PropsRead::Unsupported);
  CHECK_EQ(stock.terminate(), 0);
}

// Custom main (not TEST_MAIN): cases need argv[0] to locate mockllama.
int main(int argc, char** argv) {
  mtest::resolve_binary(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

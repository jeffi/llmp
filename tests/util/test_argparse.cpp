// util.md §3 test_argparse: every flag in llmp-spec §9 (full example
// invocation checked field-by-field), --backend full/missing/extra fields,
// duplicate names, bad URL schemes, comma-in-URL %-encoding, --port 0, port
// out of range, unknown flag, --help exit 0, missing --backend error.
#include <llmp/test/test.hpp>

#include <llmp/util/argparse.hpp>
#include <llmp/util/options.hpp>
#include <llmp/version.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <unistd.h>

using namespace llmp;

namespace {

// Runs the parser with program name "llmp" + the given args.
util::ParseResult run(const std::vector<std::string>& args, const util::Options& base = {}) {
  std::vector<std::string> full{"llmp"};
  for (const auto& a : args) full.push_back(a);
  std::vector<char*> argv;
  argv.reserve(full.size());
  for (auto& s : full) argv.push_back(const_cast<char*>(s.c_str()));
  return util::parse_args(static_cast<int>(argv.size()), argv.data(), base);
}

const std::string* err_of(const util::ParseResult& r) {
  return std::get_if<std::string>(&r.value);
}
const util::Options* opts_of(const util::ParseResult& r) {
  return std::get_if<util::Options>(&r.value);
}
const int* exit_of(const util::ParseResult& r) {
  return std::get_if<int>(&r.value);
}

// RAII stdout capture (fd dup2 → temp file) so --help/--version output can be
// asserted without spawning a subprocess. CWD-independent (uses $TMPDIR).
class StdoutCapture {
 public:
  StdoutCapture() {
    std::fflush(stdout);
    const std::string base =
        (std::filesystem::temp_directory_path() / "llmp-out-XXXXXX").string();
    std::vector<char> tmpl(base.begin(), base.end());
    tmpl.push_back('\0');
    const int fd = ::mkstemp(tmpl.data());
    if (fd >= 0) {
      path_ = tmpl.data();
      saved_ = ::dup(1);
      ::dup2(fd, 1);
      ::close(fd);
    }
  }
  ~StdoutCapture() {
    restore();
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove(path_, ec);
    }
  }
  void restore() {
    if (saved_ >= 0) {
      std::fflush(stdout);
      ::dup2(saved_, 1);
      ::close(saved_);
      saved_ = -1;
    }
  }
  std::string text() {
    restore();
    std::ifstream f(path_);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  }

 private:
  int saved_ = -1;
  std::string path_;
};

// Scoped environment-variable setter for the LLMP_API_KEY tests: applies the
// given value (or clears the variable when value == nullptr) on construction
// and restores the previous value — or clears it if it was previously unset —
// on destruction. RAII keeps every env test hermetic and stops a set key from
// leaking into a later test in the same binary (even when a REQUIRE throws).
class EnvGuard {
 public:
  EnvGuard(const char* name, const char* value) : name_(name) {
    if (const char* prev = ::getenv(name)) {
      had_prev_ = true;
      prev_ = prev;
    }
    if (value != nullptr)
      ::setenv(name, value, 1);
    else
      ::unsetenv(name);
  }
  ~EnvGuard() {
    if (had_prev_)
      ::setenv(name_.c_str(), prev_.c_str(), 1);
    else
      ::unsetenv(name_.c_str());
  }

 private:
  std::string name_;
  std::string prev_;
  bool had_prev_ = false;
};

}  // namespace

TEST(defaults_when_only_backends) {
  EnvGuard clear_key{"LLMP_API_KEY", nullptr};  // hermetic: no ambient key
  auto r = run({"--backend", "b=http://h:1"});
  const util::Options* o = opts_of(r);
  REQUIRE(o != nullptr);
  CHECK_EQ(o->listen_host, "127.0.0.1");
  CHECK_EQ(static_cast<int>(o->listen_port), 8108);
  CHECK_EQ(o->queue_timeout, std::chrono::seconds(120));
  CHECK(o->bound_full_policy == util::BoundFullPolicy::Wait);
  CHECK_EQ(o->cache_reserve, std::chrono::seconds(600));
  CHECK_EQ(o->session_ttl, std::chrono::seconds(1800));
  CHECK_EQ(o->max_bindings, 1024u);
  CHECK_EQ(o->prefix_block, 1024u);
  CHECK_EQ(o->warm_penalty, 0.25);
  CHECK_TRUE(o->warm_penalty_enabled);
  CHECK_EQ(o->retries, 2);
  CHECK_EQ(o->health_interval, std::chrono::seconds(15));
  CHECK_EQ(o->offline_probe_interval, std::chrono::seconds(60));
  CHECK_EQ(o->probe_timeout, std::chrono::seconds(5));
  CHECK_EQ(o->idle_conn_reap, std::chrono::seconds(120));
  CHECK_EQ(o->tick_interval, std::chrono::seconds(1));
  CHECK_FALSE(o->erase_on_evict);
  CHECK_EQ(o->max_body_bytes, 64ull << 20);
  CHECK_EQ(o->max_clients, 128);
  CHECK(o->api_keys.empty());
  CHECK(o->log_level == util::LogLevel::Info);
  CHECK_EQ(o->log_file, "");
  CHECK_FALSE(o->log_json);
  CHECK_EQ(o->status_interval, std::chrono::seconds(10));
  CHECK_TRUE(o->request_log);
  CHECK_TRUE(o->send_backend_header);
  CHECK_EQ(o->client_idle_timeout, std::chrono::seconds(3600));
  CHECK_EQ(o->connect_timeout, std::chrono::seconds(5));
  CHECK_EQ(o->state_file, "");  // M6b persistence OFF by default
  CHECK_FALSE(o->persist_bindings);  // M6f: bindings ride --state-file, off too
  CHECK_EQ(o->state_save_interval, std::chrono::seconds(60));
  CHECK_EQ(o->stat_ttl, std::chrono::seconds(604800));  // 7 d
  CHECK(o->tune == util::TuneLevel::Off);  // M6c: perf unwired by default
  CHECK_EQ(o->tune_min_samples, 20u);
  CHECK_EQ(o->tune_half_life, std::chrono::seconds(600));
  CHECK_EQ(o->probe_interval, std::chrono::seconds(300));  // M7 measured tier
  CHECK_EQ(o->probe_tokens, 32);
  CHECK_EQ(o->migrate_margin, 1.25);
  CHECK_EQ(o->migrate_dwell, std::chrono::seconds(45));
  CHECK_EQ(o->migrate_cooldown, std::chrono::seconds(600));
}

// The spec's CLI section, exercised as one invocation touching EVERY flag.
TEST(full_example_invocation_every_flag) {
  EnvGuard clear_key{"LLMP_API_KEY", nullptr};  // 2 keys must come only from flags
  auto r = run({
      "--host", "0.0.0.0",
      "--port", "8123",
      "--max-clients", "64",
      "--api-key", "k1",
      "--api-key", "k2",
      "--client-idle-timeout", "30m",
      "--backend", "jaguar=http://127.0.0.1:18001,slots=2,speed=2.0,model=qwen3,class=mason",
      "--backend", "taddy-1=http://localhost:18002",
      "--queue-timeout", "inf",
      "--bound-full-policy", "spill",
      "--cache-reserve", "300",
      "--session-ttl", "1h",
      "--max-bindings", "4096",
      "--prefix-block", "2048",
      "--warm-penalty", "0.5",
      "--no-warm-penalty",
      "--retries", "3",
      "--health-interval", "10",
      "--offline-probe-interval", "45",
      "--probe-timeout", "2.5",
      "--idle-conn-reap", "60",
      "--connect-timeout", "3",
      "--erase-on-evict",
      "--tick-interval", "0.5",
      "--max-body-bytes", "128M",
      "--log-level", "debug",
      "--log-file", "/tmp/llmp-cli-test.log",
      "--log-json",
      "--status-interval", "5",
      "--no-request-log",
      "--no-backend-header",
      "--state-file", "/tmp/llmp-cli-test-state.json",
      "--persist-bindings",
      "--state-save-interval", "30",
      "--stat-ttl", "48h",
      "--tune", "measured",
      "--tune-min-samples", "5",
      "--tune-half-life", "120",
      "--probe-interval", "60",
      "--probe-tokens", "64",
      "--migrate-margin", "1.5",
      "--migrate-dwell", "10",
      "--migrate-cooldown", "30",
      "--no-ui",
      "--ui-token", "dash_Tok-1",
      "--ui-interval", "0.5",
      "--ui-max-streams", "2",
      "--ui-stream-max-age", "10m",
      "--ui-slots",
      "--ui-slots-interval", "3",
      "--ui-backend-metrics",
      "--ui-backend-metrics-interval", "12",
  });
  const util::Options* o = opts_of(r);
  REQUIRE(o != nullptr);
  CHECK_EQ(o->listen_host, "0.0.0.0");
  CHECK_EQ(static_cast<int>(o->listen_port), 8123);
  CHECK_EQ(o->max_clients, 64);
  REQUIRE(o->api_keys.size() == 2);
  CHECK_EQ(o->api_keys[0], "k1");
  CHECK_EQ(o->api_keys[1], "k2");
  CHECK_EQ(o->client_idle_timeout, std::chrono::minutes(30));
  REQUIRE(o->backends.size() == 2);
  CHECK_EQ(o->backends[0].name, "jaguar");
  CHECK_EQ(o->backends[0].host, "127.0.0.1");
  CHECK_EQ(static_cast<int>(o->backends[0].port), 18001);
  CHECK_EQ(o->backends[0].slots, 2);
  CHECK_EQ(o->backends[0].speed, 2.0);
  CHECK_EQ(o->backends[0].model, "qwen3");
  CHECK_EQ(o->backends[0].pool_class, "mason");  // M7: class= pooling tag
  CHECK_EQ(o->backends[1].name, "taddy-1");
  CHECK_EQ(o->backends[1].host, "localhost");
  CHECK_EQ(static_cast<int>(o->backends[1].port), 18002);
  CHECK_EQ(o->backends[1].slots, 1);  // defaults
  CHECK_EQ(o->backends[1].speed, 1.0);
  CHECK_EQ(o->backends[1].model, "");
  CHECK(util::is_indefinite(o->queue_timeout));
  CHECK(o->bound_full_policy == util::BoundFullPolicy::Spill);
  CHECK_EQ(o->cache_reserve, std::chrono::seconds(300));
  CHECK_EQ(o->session_ttl, std::chrono::hours(1));
  CHECK_EQ(o->max_bindings, 4096u);
  CHECK_EQ(o->prefix_block, 2048u);
  CHECK_EQ(o->warm_penalty, 0.5);
  CHECK_FALSE(o->warm_penalty_enabled);  // --no-warm-penalty wins after set
  CHECK_EQ(o->retries, 3);
  CHECK_EQ(o->health_interval, std::chrono::seconds(10));
  CHECK_EQ(o->offline_probe_interval, std::chrono::seconds(45));
  CHECK_EQ(o->probe_timeout, std::chrono::milliseconds(2500));
  CHECK_EQ(o->idle_conn_reap, std::chrono::seconds(60));
  CHECK_EQ(o->connect_timeout, std::chrono::seconds(3));
  CHECK_TRUE(o->erase_on_evict);
  CHECK_EQ(o->tick_interval, std::chrono::milliseconds(500));
  CHECK_EQ(o->max_body_bytes, 128ull << 20);
  CHECK(o->log_level == util::LogLevel::Debug);
  CHECK_EQ(o->log_file, "/tmp/llmp-cli-test.log");
  CHECK_TRUE(o->log_json);
  CHECK_EQ(o->status_interval, std::chrono::seconds(5));
  CHECK_FALSE(o->request_log);
  CHECK_FALSE(o->send_backend_header);
  CHECK_EQ(o->state_file, "/tmp/llmp-cli-test-state.json");
  CHECK(o->persist_bindings);
  CHECK_EQ(o->state_save_interval, std::chrono::seconds(30));
  CHECK_EQ(o->stat_ttl, std::chrono::hours(48));
  CHECK(o->tune == util::TuneLevel::Measured);
  CHECK_EQ(o->tune_min_samples, 5u);
  CHECK_EQ(o->tune_half_life, std::chrono::seconds(120));
  CHECK_EQ(o->probe_interval, std::chrono::seconds(60));   // M7 measured tier
  CHECK_EQ(o->probe_tokens, 64);
  CHECK_EQ(o->migrate_margin, 1.5);
  CHECK_EQ(o->migrate_dwell, std::chrono::seconds(10));
  CHECK_EQ(o->migrate_cooldown, std::chrono::seconds(30));
  CHECK_FALSE(o->ui);  // --no-ui
  CHECK_EQ(o->ui_token, "dash_Tok-1");
  CHECK_EQ(o->ui_interval, std::chrono::milliseconds(500));
  CHECK_EQ(o->ui_max_streams, 2);
  CHECK_EQ(o->ui_stream_max_age, std::chrono::minutes(10));
  CHECK_TRUE(o->ui_slots);
  CHECK_EQ(o->ui_slots_interval, std::chrono::seconds(3));
  CHECK_TRUE(o->ui_backend_metrics);
  CHECK_EQ(o->ui_backend_metrics_interval, std::chrono::seconds(12));
  CHECK(util::validate(*o).empty());  // the whole invocation is a valid config
}

// ---------------------------------------------------------------- dashboard --
TEST(dashboard_defaults_are_on_with_a_to_be_minted_token) {
  auto r = run({"--backend", "b=http://h:1"});
  const util::Options* o = opts_of(r);
  REQUIRE(o != nullptr);
  CHECK_TRUE(o->ui);                            // the page is on by default
  CHECK_EQ(o->ui_token, "");                    // empty = the app mints one
  CHECK_EQ(o->ui_interval, std::chrono::seconds(1));
  CHECK_EQ(o->ui_max_streams, 4);
  CHECK_EQ(o->ui_stream_max_age, std::chrono::seconds(3600));
  CHECK_TRUE(o->ui_slots);
  CHECK_EQ(o->ui_slots_interval, std::chrono::seconds(2));
  CHECK_FALSE(o->ui_backend_metrics);  // the /metrics poll is opt-in: the
                                       // fleet pays per poll and per byte
  CHECK_EQ(o->ui_backend_metrics_interval, std::chrono::seconds(10));
  CHECK(util::validate(*o).empty());
}

TEST(dashboard_token_precedence_is_defaults_env_flag) {
  // $LLMP_UI_TOKEN is the `ps`-invisible form; an explicit flag still wins, and
  // --ui-token= is an explicit "mint one", overriding the env too.
  EnvGuard env_tok{"LLMP_UI_TOKEN", "env_token"};
  {
    auto r = run({"--backend", "b=http://h:1"});
    const util::Options* o = opts_of(r);
    REQUIRE(o != nullptr);
    CHECK_EQ(o->ui_token, "env_token");
  }
  {
    auto r = run({"--backend", "b=http://h:1", "--ui-token", "flag_token"});
    const util::Options* o = opts_of(r);
    REQUIRE(o != nullptr);
    CHECK_EQ(o->ui_token, "flag_token");
  }
  {
    auto r = run({"--backend", "b=http://h:1", "--ui-token="});
    const util::Options* o = opts_of(r);
    REQUIRE(o != nullptr);
    CHECK_EQ(o->ui_token, "");  // explicit empty survives the env
  }
  {
    EnvGuard bad{"LLMP_UI_TOKEN", "not a header-safe token!"};
    auto r = run({"--backend", "b=http://h:1"});
    CHECK(err_of(r) != nullptr);  // reported, never silently dropped
  }
}

TEST(dashboard_token_lexical_rules) {
  // The token is injected into the page and echoed as a Bearer value: only
  // [A-Za-z0-9_-] round-trips through both without escaping.
  auto ok = run({"--backend", "b=http://h:1", "--ui-token", "ok_Tok-9"});
  CHECK(opts_of(ok) != nullptr);
  for (const char* bad : {"has space", "quote\"d", "html<script>", "nl\nx", "ünicode"}) {
    auto r = run({"--backend", "b=http://h:1", "--ui-token", bad});
    CHECK(err_of(r) != nullptr);
  }
}

TEST(dashboard_value_rules_are_rejected_where_they_are_useless) {
  // Range rules belong to validate() (the parser only checks the shape), so
  // each case parses and then fails validation.
  auto zero_streams = run({"--backend", "b=http://h:1", "--ui-max-streams", "0"});
  REQUIRE(opts_of(zero_streams) != nullptr);
  CHECK_FALSE(util::validate(*opts_of(zero_streams)).empty());
  // 0 or inf would leave the stream with no tick at all.
  for (const char* bad : {"0", "inf"}) {
    auto r = run({"--backend", "b=http://h:1", "--ui-interval", bad});
    REQUIRE(opts_of(r) != nullptr);
    CHECK_FALSE(util::validate(*opts_of(r)).empty());
  }
  auto zero_slots = run({"--backend", "b=http://h:1", "--ui-slots-interval", "0"});
  REQUIRE(opts_of(zero_slots) != nullptr);
  CHECK_FALSE(util::validate(*opts_of(zero_slots)).empty());
  // The /metrics tier has a FLOOR, not just a > 0 check: the fleet's cost
  // model (one stdlib connection and ~15 KB per backend per poll) is why
  // "never at the 1-2 s tier" is a decision, and decisions bind in validate.
  for (const char* bad : {"0", "4", "inf"}) {
    auto r = run({"--backend", "b=http://h:1", "--ui-backend-metrics-interval", bad});
    REQUIRE(opts_of(r) != nullptr);
    CHECK_FALSE(util::validate(*opts_of(r)).empty());
  }
  auto ok_metrics = run({"--backend", "b=http://h:1", "--ui-backend-metrics-interval", "5"});
  REQUIRE(opts_of(ok_metrics) != nullptr);
  CHECK(util::validate(*opts_of(ok_metrics)).empty());  // the floor is inclusive
  // inf IS meaningful for the age cap (never close on age).
  auto inf_age = run({"--backend", "b=http://h:1", "--ui-stream-max-age", "inf"});
  REQUIRE(opts_of(inf_age) != nullptr);
  CHECK(util::is_indefinite(opts_of(inf_age)->ui_stream_max_age));
  CHECK_EQ(util::validate(*opts_of(inf_age)), "");
  // Every stream holds a worker thread: the dashboard cannot out-budget the
  // proxy it is watching.
  auto too_many =
      run({"--backend", "b=http://h:1", "--max-clients", "2", "--ui-max-streams", "8"});
  REQUIRE(opts_of(too_many) != nullptr);
  CHECK_FALSE(util::validate(*opts_of(too_many)).empty());
  // ... and with the UI off, no stream can exist, so no budget is at risk.
  auto off = run({"--backend", "b=http://h:1", "--max-clients", "2",
                  "--ui-max-streams", "8", "--no-ui"});
  REQUIRE(opts_of(off) != nullptr);
  CHECK_EQ(util::validate(*opts_of(off)), "");
}

TEST(key_value_equals_form) {
  auto r = run({"--backend=n=http://h:9", "--port=9090", "--host=::1", "--log-level=warn"});
  const util::Options* o = opts_of(r);
  REQUIRE(o != nullptr);
  CHECK_EQ(static_cast<int>(o->listen_port), 9090);
  CHECK_EQ(o->listen_host, "::1");
  CHECK(o->log_level == util::LogLevel::Warn);
  REQUIRE(o->backends.size() == 1);
  CHECK_EQ(o->backends[0].name, "n");
  CHECK_EQ(static_cast<int>(o->backends[0].port), 9);
}

TEST(state_file_flags_edge_cases) {
  {  // 0 is a LEGAL --state-save-interval (shutdown-only saves, M6b §6)
    auto r = run({"--backend", "b=http://h:1", "--state-file", "/tmp/s.json",
                  "--state-save-interval", "0"});
    const util::Options* o = opts_of(r);
    REQUIRE(o != nullptr);
    CHECK_EQ(o->state_save_interval, std::chrono::seconds(0));
  }
  {  // empty value rejected (a path-less state file is a config typo)
    auto r = run({"--backend", "b=http://h:1", "--state-file", ""});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "--state-file must not be empty");
  }
  {  // missing value must not swallow the next flag
    auto r = run({"--backend", "b=http://h:1", "--state-file", "--log-json"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "missing value for --state-file");
  }
}

TEST(persist_bindings_flags) {  // M6f, decision #38
  {  // parses bare; validates alongside --state-file (tune already implies)
    auto r = run({"--backend", "b=http://h:1", "--tune", "observe",
                  "--state-file", "/tmp/s.json", "--persist-bindings"});
    const util::Options* o = opts_of(r);
    REQUIRE(o != nullptr);
    CHECK(o->persist_bindings);
    CHECK(util::validate(*o).empty());
  }
  {  // dead-flag rule: needs a state file to live in (same doctrine as #35)
    auto r = run({"--backend", "b=http://h:1", "--tune", "observe",
                  "--persist-bindings"});
    const util::Options* o = opts_of(r);
    REQUIRE(o != nullptr);  // PARSES — validate() is what rejects the combo
    CHECK_CONTAINS(util::validate(*o), "--persist-bindings requires --state-file");
  }
  {  // boolean: a value is a usage error, not a silent truthy
    auto r = run({"--backend", "b=http://h:1", "--persist-bindings=1"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "takes no value");
  }
}

TEST(tune_flag_values_and_gates) {
  {  // every tier parses (case-insensitive, = form too)
    for (auto [arg, want] : std::vector<std::pair<const char*, util::TuneLevel>>{
             {"off", util::TuneLevel::Off}, {"observe", util::TuneLevel::Observe},
             {"OBSERVE", util::TuneLevel::Observe}, {"speed", util::TuneLevel::Speed},
             {"load", util::TuneLevel::Load}, {"cache", util::TuneLevel::Cache},
             {"measured", util::TuneLevel::Measured},
             {"MEASURED", util::TuneLevel::Measured}}) {
      auto r = run({"--backend", "b=http://h:1", "--tune", arg});
      const util::Options* o = opts_of(r);
      REQUIRE(o != nullptr);
      CHECK(o->tune == want);
      CHECK(util::validate(*o).empty());
    }
  }
  {  // garbage value
    auto r = run({"--backend", "b=http://h:1", "--tune=ultraspeed"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "invalid value for --tune");
    CHECK_CONTAINS(*e, "off|observe|speed|load|cache");
  }
  {  // missing value must not swallow the next flag
    auto r = run({"--backend", "b=http://h:1", "--tune", "--log-json"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "missing value for --tune");
  }
  {  // knobs parse
    auto r = run({"--backend", "b=http://h:1", "--tune=observe",
                  "--tune-min-samples", "3", "--tune-half-life", "0.5"});
    const util::Options* o = opts_of(r);
    REQUIRE(o != nullptr);
    CHECK_EQ(o->tune_min_samples, 3u);
    CHECK_EQ(o->tune_half_life, std::chrono::milliseconds(500));
    CHECK(util::validate(*o).empty());
  }
  {  // 0 samples would make every empty bin "hot" — rejected by validate
    auto r = run({"--backend", "b=http://h:1", "--tune=observe",
                  "--tune-min-samples", "0"});
    REQUIRE(opts_of(r) != nullptr);  // parses; validate owns the >= 1 rule
    CHECK_CONTAINS(util::validate(*opts_of(r)), "--tune-min-samples");
  }
}

TEST(state_file_requires_a_tune_tier) {
  {  // M6c/decision #35: at off NOTHING is collected ⇒ a state file is a typo
    auto r = run({"--backend", "b=http://h:1", "--state-file", "/tmp/s.json"});
    REQUIRE(opts_of(r) != nullptr);  // parses; the COMBINATION is invalid
    const std::string verr = util::validate(*opts_of(r));
    CHECK_CONTAINS(verr, "--state-file requires --tune=observe");
  }
  {  // every non-off tier makes persistence meaningful
    for (const char* t : {"observe", "speed", "load", "cache", "measured"}) {
      auto r = run({"--backend", "b=http://h:1", "--tune", t,
                    "--state-file", "/tmp/s.json"});
      const util::Options* o = opts_of(r);
      REQUIRE(o != nullptr);
      CHECK(util::validate(*o).empty());
    }
  }
  {  // the M6b durations remain valid on their own (harmless when inert)
    auto r = run({"--backend", "b=http://h:1", "--state-save-interval", "5",
                  "--stat-ttl", "2h"});
    REQUIRE(opts_of(r) != nullptr);
    CHECK(util::validate(*opts_of(r)).empty());
  }
}

TEST(base_options_are_applied_onto_config_file_hook_point) {
  util::Options base;
  base.listen_port = 9999;
  util::BackendOpt b;
  b.name = "fromfile";
  b.host = "10.0.0.1";
  b.port = 1234;
  base.backends.push_back(b);
  auto r = run({"--port", "7", "--backend", "fromcli=http://c:1"}, base);
  const util::Options* o = opts_of(r);
  REQUIRE(o != nullptr);
  CHECK_EQ(static_cast<int>(o->listen_port), 7);  // flag overrides base
  REQUIRE(o->backends.size() == 2);               // repeatable appends
  CHECK_EQ(o->backends[0].name, "fromfile");
  CHECK_EQ(o->backends[1].name, "fromcli");
}

// ---- $LLMP_API_KEY: the `ps`-invisible preferred source of the Bearer key ----
TEST(api_key_env_single) {
  EnvGuard env{"LLMP_API_KEY", "env-secret"};
  auto r = run({"--backend", "b=http://h:1"});
  const util::Options* o = opts_of(r);
  REQUIRE(o != nullptr);
  REQUIRE(o->api_keys.size() == 1);
  CHECK_EQ(o->api_keys[0], "env-secret");
}

TEST(api_key_env_empty_is_open_proxy) {
  EnvGuard env{"LLMP_API_KEY", ""};  // set-but-empty behaves exactly like unset
  auto r = run({"--backend", "b=http://h:1"});
  const util::Options* o = opts_of(r);
  REQUIRE(o != nullptr);
  CHECK(o->api_keys.empty());
}

TEST(api_key_env_absent_is_open_proxy) {
  EnvGuard env{"LLMP_API_KEY", nullptr};  // explicitly unset for this run
  auto r = run({"--backend", "b=http://h:1"});
  const util::Options* o = opts_of(r);
  REQUIRE(o != nullptr);
  CHECK(o->api_keys.empty());
}

TEST(api_key_env_and_flag_union) {
  // defaults < env < flags is additive for the accepted-key set: a repeatable
  // flag AND the env var all contribute. Flags land first (parsed in-loop),
  // env appended after the loop.
  EnvGuard env{"LLMP_API_KEY", "env-secret"};
  auto r = run({"--backend", "b=http://h:1", "--api-key", "flag-a", "--api-key", "flag-b"});
  const util::Options* o = opts_of(r);
  REQUIRE(o != nullptr);
  REQUIRE(o->api_keys.size() == 3);
  CHECK_EQ(o->api_keys[0], "flag-a");
  CHECK_EQ(o->api_keys[1], "flag-b");
  CHECK_EQ(o->api_keys[2], "env-secret");
}

TEST(backend_url_forms) {
  auto r = run({"--backend", "a=http://h",                  // omitted port → 80
                "--backend", "b=http://h:8080/path/prefix",  // path prefix accepted
                "--backend", "c=http://ho%2Cst:8080",        // %-encoded comma
                "--backend", "d=http://[::1]:9/x",           // IPv6 literal
                "--backend", "e=HTTP://UPPER.example:1"});   // scheme ic
  const util::Options* o = opts_of(r);
  REQUIRE(o != nullptr);
  REQUIRE(o->backends.size() == 5);
  CHECK_EQ(static_cast<int>(o->backends[0].port), 80);
  CHECK_EQ(o->backends[1].host, "h");
  CHECK_EQ(static_cast<int>(o->backends[1].port), 8080);
  CHECK_EQ(o->backends[2].host, "ho,st");  // comma decoded
  CHECK_EQ(o->backends[3].host, "::1");
  CHECK_EQ(static_cast<int>(o->backends[3].port), 9);
  CHECK_EQ(o->backends[4].host, "UPPER.example");
}

TEST(backend_https_rejected_with_tunnel_hint) {
  auto r = run({"--backend", "b=https://host:1"});
  const std::string* e = err_of(r);
  REQUIRE(e != nullptr);
  CHECK_CONTAINS(*e, "TLS not supported");
  CHECK_CONTAINS(*e, "ssh tunnel");
  CHECK_CONTAINS(*e, "https://host:1");
}

TEST(backend_bad_schemes) {
  for (const char* spec : {"b=ftp://h:1", "b=h://x", "b=//h:1"}) {
    auto r = run({"--backend", spec});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "scheme");
  }
}

TEST(backend_missing_and_extra_fields) {
  {
    auto r = run({"--backend"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "--backend");  // missing value
  }
  {
    auto r = run({"--backend", "justaname"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "NAME=URL");
  }
  {
    auto r = run({"--backend", "=http://h:1"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "NAME");
  }
  {
    auto r = run({"--backend", "b="});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "URL");
  }
  {
    auto r = run({"--backend", "b=http://h:1,extra=7"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "extra");
    CHECK_CONTAINS(*e, "slots");  // message names the valid fields
  }
  {
    auto r = run({"--backend", "b=http://h:1,novalue"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "novalue");
  }
  {
    auto r = run({"--backend", "b=http://h:1,slots=x"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "slots");
  }
  {
    auto r = run({"--backend", "b=http://h:1,slots=1,slots=2"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "duplicate");
  }
  {
    auto r = run({"--backend", "b=http://h:99999"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "port");
  }
  {
    auto r = run({"--backend", "b=http://h:"});  // explicit empty port is not 80
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "port");
  }
}

TEST(parse_backend_spec_direct) {
  const auto b = util::parse_backend_spec("jag=http://127.0.0.1:18001,slots=2,speed=2.5,model=m1");
  REQUIRE(b.has_value());
  CHECK_EQ(b->name, "jag");
  CHECK_EQ(b->host, "127.0.0.1");
  CHECK_EQ(static_cast<int>(b->port), 18001);
  CHECK_EQ(b->slots, 2);
  CHECK_EQ(b->speed, 2.5);
  CHECK_EQ(b->model, "m1");

  const auto m = util::parse_backend_spec("x=http://h");
  REQUIRE(m.has_value());
  CHECK_EQ(static_cast<int>(m->port), 80);
  CHECK_EQ(m->slots, 1);
  CHECK_EQ(m->speed, 1.0);

  CHECK_FALSE(util::parse_backend_spec("noequals").has_value());
  CHECK_FALSE(util::parse_backend_spec("x=https://h").has_value());
  CHECK_FALSE(util::parse_backend_spec("x=http://h,bogus=1").has_value());
  CHECK_FALSE(util::parse_backend_spec("x=http://h,speed=fast").has_value());
  CHECK_FALSE(util::parse_backend_spec("").has_value());
}

TEST(port_edge_cases) {
  {
    auto r = run({"--backend", "b=http://h:1", "--port", "0"});  // 0 = ephemeral, legal
    const util::Options* o = opts_of(r);
    REQUIRE(o != nullptr);
    CHECK_EQ(static_cast<int>(o->listen_port), 0);
  }
  {
    auto r = run({"--backend", "b=http://h:1", "--port", "65535"});
    const util::Options* o = opts_of(r);
    REQUIRE(o != nullptr);
    CHECK_EQ(static_cast<int>(o->listen_port), 65535);
  }
  {
    auto r = run({"--port", "65536"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "--port");
    CHECK_CONTAINS(*e, "65536");
  }
  {
    auto r = run({"--port", "-1"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "--port");
  }
  {
    auto r = run({"--port", "abc"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "abc");  // offending token named (§2 behavior notes)
  }
}

TEST(unknown_flag_reports_token) {
  auto r = run({"--backend", "b=http://h:1", "--frobbed"});
  const std::string* e = err_of(r);
  REQUIRE(e != nullptr);
  CHECK_CONTAINS(*e, "--frobbed");
  CHECK_CONTAINS(*e, "--help");
}

TEST(missing_value_and_flag_like_value) {
  {
    auto r = run({"--backend", "b=http://h:1", "--port"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "missing value for --port");
  }
  {
    // a following flag must NOT be swallowed as a value
    auto r = run({"--backend", "b=http://h:1", "--log-file", "--log-json"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "missing value for --log-file");
  }
  {
    auto r = run({"positional"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "positional");
  }
  {
    auto r = run({"--", "tail"});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "tail");
  }
  {
    auto r = run({"--log-json=1"});  // boolean flag with value
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, "takes no value");
  }
}

TEST(bad_values_named_per_flag) {
  struct Bad {
    const char* flag;
    const char* val;
  };
  const Bad bads[] = {
      {"--queue-timeout", "banana"}, {"--session-ttl", "5x"},
      {"--tick-interval", "-1"},     {"--bound-full-policy", "bounce"},
      {"--log-level", "loud"},       {"--max-body-bytes", "64Q"},
      {"--max-clients", "many"},     {"--retries", "two"},
      {"--warm-penalty", "heavy"},   {"--prefix-block", "kilo"},
  };
  for (const auto& b : bads) {
    auto r = run({std::string(b.flag), std::string(b.val)});
    const std::string* e = err_of(r);
    REQUIRE(e != nullptr);
    CHECK_CONTAINS(*e, b.flag);
    CHECK_CONTAINS(*e, b.val);
  }
}

TEST(duplicate_backend_names_caught_by_validate_not_parser) {
  auto r = run({"--backend", "dup=http://a:1", "--backend", "dup=http://b:2"});
  const util::Options* o = opts_of(r);
  REQUIRE(o != nullptr);  // parse succeeds…
  CHECK_EQ(o->backends.size(), 2u);
  const std::string v = util::validate(*o);
  CHECK_FALSE(v.empty());  // …validate flags it
  CHECK_CONTAINS(v, "dup");
}

TEST(missing_backend_is_a_config_error) {
  auto r = run({"--port", "9"});  // parses fine (defaults)…
  const util::Options* o = opts_of(r);
  REQUIRE(o != nullptr);
  const std::string v = util::validate(*o);
  CHECK_FALSE(v.empty());  // …but "at least one backend required" per §9
  CHECK_CONTAINS(v, "--backend");
}

TEST(help_exits_zero_with_usage) {
  for (const char* flag : {"-h", "--help"}) {
    std::string out;
    {
      StdoutCapture cap;
      auto r = run({std::string(flag)});
      const int* code = exit_of(r);
      CHECK(code != nullptr);
      if (code) CHECK_EQ(*code, 0);
      out = cap.text();
    }
    CHECK_CONTAINS(out, "usage: llmp");
    CHECK_CONTAINS(out, "--backend");
    CHECK_CONTAINS(out, "--queue-timeout");
    CHECK_CONTAINS(out, "--no-backend-header");
  }
}

TEST(version_exits_zero_per_spec_format) {
  for (const char* flag : {"-V", "--version"}) {
    std::string out;
    {
      StdoutCapture cap;
      auto r = run({std::string(flag)});
      const int* code = exit_of(r);
      REQUIRE(code != nullptr);
      CHECK_EQ(*code, 0);
      out = cap.text();
    }
    // "llmp <version> (<build type>, <compiler>)" — llmp-spec §9.
    const std::string want = std::string("llmp ") + LLMP_VERSION + " (";
    CHECK_CONTAINS(out, want);
    CHECK_CONTAINS(out, LLMP_COMPILER);
    CHECK_CONTAINS(out, ")\n");
  }
}

TEST(help_wins_over_later_errors) {
  StdoutCapture cap;
  auto r = run({"--help", "--frobbed"});
  CHECK(exit_of(r) != nullptr);
  cap.restore();
}

TEST_MAIN()

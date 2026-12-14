// status module — functional suite (status.md §5): test_model_apply,
// test_tps_estimator, test_console_golden, test_jsonl_schema,
// test_render_stats. No network; fake/injected time wherever the API
// injects (snapshot/render `now`); the t/s estimator is event-arrival-paced
// (see test_tps_estimator notes). Console/JSONL goldens are captured with a
// dup2'd stderr (status.md §3: stderr is the stream identity) and compared
// byte-exact after normalizing the wall-clock "[HH:MM:SS]" token — the only
// content a fake clock cannot pin (llmp-spec §5: wall clock is legal in
// output only; decision #19d: goldens are plain byte streams).
#include <llmp/test/test.hpp>

#include <llmp/json/json.hpp>
#include <llmp/status/events.hpp>
#include <llmp/status/model.hpp>
#include <llmp/status/view.hpp>
#include <llmp/util/time.hpp>

#include <cctype>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

using namespace llmp;       // test-only convenience (json::, util::, test::)
using namespace llmp::status;
using llmp::util::Duration;
using llmp::util::TimePoint;

namespace {

// ---- stderr capture (dup2 of fd 2; the freopen trick, restore-safe) --------
class StderrCapture {
 public:
  StderrCapture() {
    static int counter = 0;
    // getpid(): concurrent instances of the same binary reset the static
    // counter — shared paths let O_TRUNC eat each other's captures.
    path_ = (std::filesystem::temp_directory_path() /
             ("llmp-status-cap-" + std::to_string(::getpid()) + "-" +
              std::to_string(counter++) + ".log"))
                .string();
    const int fd = ::open(path_.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    saved_ = ::dup(2);
    if (::dup2(fd, 2) < 0) {
      ::close(saved_);
      saved_ = -1;
    }
    ::close(fd);
  }
  ~StderrCapture() {
    if (saved_ >= 0) {
      ::dup2(saved_, 2);
      ::close(saved_);
    }
    std::remove(path_.c_str());
  }
  StderrCapture(const StderrCapture&) = delete;
  StderrCapture& operator=(const StderrCapture&) = delete;
  std::string content() const {
    std::ifstream in(path_, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  }

 private:
  std::string path_;
  int saved_ = -1;
};

// ---- wall-clock token normalization ----------------------------------------
inline bool is_ts_at(const std::string& s, size_t i) {
  return i + 10 <= s.size() && s[i] == '[' &&
         std::isdigit(static_cast<unsigned char>(s[i + 1])) &&
         std::isdigit(static_cast<unsigned char>(s[i + 2])) && s[i + 3] == ':' &&
         std::isdigit(static_cast<unsigned char>(s[i + 4])) &&
         std::isdigit(static_cast<unsigned char>(s[i + 5])) && s[i + 6] == ':' &&
         std::isdigit(static_cast<unsigned char>(s[i + 7])) &&
         std::isdigit(static_cast<unsigned char>(s[i + 8])) && s[i + 9] == ']';
}

std::string norm_ts(const std::string& in) {
  std::string out;
  size_t i = 0;
  while (i < in.size()) {
    if (is_ts_at(in, i)) {
      out += "[HH:MM:SS]";
      i += 10;
    } else {
      out += in[i];
      ++i;
    }
  }
  return out;
}

// Normalize platform-varying steady-clock epoch values (t_start/t_head/
// t_first_token/t_end/down_since/last_seen/t/t_last) in stats JSON to TIME.
std::string norm_times(std::string s) {
  static const char* keys[] = {"\"t_start\":", "\"t_head\":", "\"t_first_token\":",
                               "\"t_end\":", "\"down_since\":", "\"last_seen\":",
                               "\"t\":", "\"t_last\":"};
  for (const char* k : keys) {
    size_t pos = 0;
    const std::string key{k};
    while ((pos = s.find(key, pos)) != std::string::npos) {
      size_t v = pos + key.size();
      size_t e = v;
      while (e < s.size() && s[e] != ',' && s[e] != '}' && s[e] != ']') ++e;
      const std::string val = s.substr(v, e - v);
      if (val != "0.0" && val != "0") {
        s.replace(v, e - v, "TIME");  // 0/0.0 = epoch-while-up → pinned as-is
        pos = v + 4;
      } else {
        pos = e;
      }
    }
  }
  return s;
}

json::Value parse_json_str(std::string_view text) {
  auto r = json::parse(text);
  if (auto* v = std::get_if<json::Value>(&r)) return std::move(*v);
  return json::Value();  // Null sentinel — callers' goldens flag the failure
}

// ---- tiny event builders ----------------------------------------------------
EvRequestStart start_ev(std::string s, std::string b, uint64_t rb = 100) {
  return EvRequestStart{std::move(s), std::move(b), "chat", true, rb};
}
EvRequestDone done_ev(std::string s, std::string b, int status = 200,
                      Duration ttft = Duration{0}, Duration dur = Duration{0},
                      uint64_t tokens = 0, double tps = 0.0) {
  return EvRequestDone{std::move(s), std::move(b), status, ttft, dur, tokens, tps,
                       false, false, false};
}

}  // namespace

// ---------------------------------------------------------------------------
TEST(test_model_apply) {
  StatusModel m;
  {  // empty state
    const auto s0 = m.snapshot(util::now());
    CHECK_EQ(s0.backends.size(), 0u);
    CHECK_EQ(s0.live.size(), 0u);
    CHECK_EQ(s0.bindings.size(), 0u);
    CHECK_EQ(s0.recent.size(), 0u);
    CHECK_EQ(s0.queue_depth, 0);
    CHECK_EQ(s0.bindings_total, 0);
    CHECK_EQ(s0.in_flight, 0);
    CHECK_EQ(s0.clients_active, 0);
    CHECK_TRUE(s0.queued_oldest_age_s == 0.0);
  }

  m.emit(EvBackendState{"jaguar", true, ""});
  m.emit(start_ev("p3f9a12c", "jaguar", 123));
  m.emit(EvRequestProgress{"p3f9a12c", "jaguar", 2});
  {
    const auto s = m.snapshot(util::now());
    CHECK_EQ(s.backends.size(), 1u);
    CHECK_TRUE(s.backends[0].healthy);            // EvBackendState mutates health
    CHECK_EQ(s.backends[0].active, 1);            // Start mirror
    CHECK_EQ(s.live.size(), 1u);
    CHECK_EQ(s.live[0].session, std::string("p3f9a12c"));  // FULL id in snapshot
    CHECK_EQ(s.live[0].tokens, 2ull);
    CHECK_EQ(s.in_flight, 1);
  }

  m.emit(done_ev("p3f9a12c", "jaguar", 200, Duration{100}, Duration{5000}, 100, 20.0));
  {
    const auto s = m.snapshot(util::now());
    CHECK_EQ(s.live.size(), 0u);                  // Done closes live entry
    CHECK_EQ(s.backends[0].active, 0);
    CHECK_EQ(s.recent.size(), 1u);
    CHECK_EQ(s.recent[0].session, std::string("p3f9a12c"));  // truncated per §5.3
    CHECK_EQ(s.recent[0].sse_events, 100ull);
    CHECK_EQ(s.recent[0].req_bytes, 123ull);      // carried via Start→live mirror
    CHECK_TRUE(s.recent[0].tps == 20.0);
    CHECK_TRUE(s.backends[0].tok_per_s_ewma == 20.0);  // first EWMA sample
  }

  m.emit(EvBackendState{"jaguar", false, "connect refused"});
  {
    const auto s = m.snapshot(util::now());
    CHECK_FALSE(s.backends[0].healthy);
    CHECK_EQ(s.backends[0].last_error, std::string("connect refused"));
    CHECK_TRUE(s.backends[0].last_down_since != TimePoint{});
  }

  m.emit(done_ev("pZZ", "taddy-9"));  // Done-without-Start: ephemeral create+close
  {
    const auto s = m.snapshot(util::now());
    CHECK_EQ(s.recent.size(), 2u);
    CHECK_EQ(s.recent[0].session, std::string("pZZ"));   // newest first
    CHECK_EQ(s.live.size(), 0u);
    CHECK_EQ(s.backends.size(), 2u);                     // taddy-9 materialized
    CHECK_EQ(s.backends[1].active, 0);                   // never negative
  }

  m.emit(EvQueue{"", 3});
  m.emit(EvQueue{"jaguar", 2});
  m.emit(EvSessionBound{"p1", "jaguar", "prefix"});
  m.emit(EvSessionBound{"p2", "taddy-9", "load"});
  m.emit(EvSessionEvicted{"p1", "jaguar", "ttl"});
  {
    const auto s = m.snapshot(util::now());
    CHECK_EQ(s.queue_depth, 3);                  // global mirror
    CHECK_EQ(s.backends[0].queued, 2);           // per-backend mirror
    CHECK_EQ(s.bindings_total, 1);
    CHECK_EQ(s.bindings.size(), 1u);
    CHECK_EQ(s.bindings[0].session, std::string("p2"));
  }

  {  // ring wraparound: 300 dones, cap 256, newest first
    StatusModel w;
    for (int i = 0; i < 300; ++i) w.emit(done_ev("s" + std::to_string(i), "b"));
    const auto s = w.snapshot(util::now());
    CHECK_EQ(s.recent.size(), 256u);
    CHECK_EQ(s.recent[0].session, std::string("s299"));
    CHECK_EQ(s.recent[255].session, std::string("s44"));
    CHECK_EQ(w.events_since(0).size(), 300u);    // delivery ring 1024 > 300
  }

  {  // live-map cap (≤ kLiveCap = 128, the --max-clients default)
    StatusModel c;
    for (int i = 0; i < 140; ++i) c.emit(start_ev("sess" + std::to_string(i), "b"));
    CHECK_EQ(c.snapshot(util::now()).live.size(), 128u);
  }

  {  // snapshot isolation: snapshot is a value; later emits don't touch it
    StatusModel iso;
    iso.emit(start_ev("a", "b"));
    const auto snap = iso.snapshot(util::now());
    iso.emit(start_ev("c", "d"));
    iso.emit(EvBackendState{"z", true, ""});
    CHECK_EQ(snap.live.size(), 1u);
    CHECK_EQ(snap.backends.size(), 1u);
    const auto later = iso.snapshot(util::now());
    CHECK_EQ(later.live.size(), 2u);
    CHECK_EQ(later.backends.size(), 3u);
  }

  {  // gauge merge: gauge-owned fields win, model fields merge, re-entrancy
    // (a snapshot() from INSIDE the gauge only terminates because gauges run
    // with L4 released — the §4.4 snapshot protocol, deadlock tripwire)
    StatusModel g;
    g.emit(EvBackendState{"jaguar", true, ""});
    bool trip_done = false;
    g.set_pull_gauges([&g, &trip_done](StatusModel::Snapshot& s) {
      StatusModel::BackendSnap b{};
      b.name = "jaguar";
      b.url = "http://h:1/";
      b.slots = 4;
      b.active = 3;  // authoritative lease count (C18 Router::snapshot)
      s.backends.push_back(b);
      s.clients_active = 5;
      s.queue_depth = 9;
      s.bindings_total = 7;
      s.queued_oldest_age_s = 1.5;
      if (!trip_done) {
        trip_done = true;  // inner call must NOT recurse unboundedly (flag)
        const auto inner = g.snapshot(util::now());
        CHECK_EQ(inner.clients_active, 5);  // gauge re-ran (no recursion) —
                                            // terminates precisely because
                                            // L4 is not held across gauges
      }
    });
    const auto s = g.snapshot(util::now());
    CHECK_TRUE(trip_done);
    CHECK_EQ(s.backends.size(), 1u);
    CHECK_EQ(s.backends[0].slots, 4);            // gauge-owned
    CHECK_EQ(s.backends[0].active, 3);           // gauge-owned (lease truth)
    CHECK_TRUE(s.backends[0].healthy);           // event-owned
    CHECK_EQ(s.backends[0].url, std::string("http://h:1/"));
    CHECK_EQ(s.clients_active, 5);
    CHECK_EQ(s.queue_depth, 9);
    CHECK_EQ(s.bindings_total, 7);
    CHECK_TRUE(s.queued_oldest_age_s == 1.5);
  }

  {  // null sink + emit_noop wiring helpers never crash
    StatusEvent ev = EvAlert{"all_backends_down", util::LogLevel::Warn, "x"};
    null_sink().emit(ev);
    emit_noop(ev);
    CHECK_TRUE(true);
  }
}

// ---------------------------------------------------------------------------
// t/s estimator (status.md §4): 2 s sliding window + EWMA α=0.3. The frozen
// emit() signature carries no time parameter (events.hpp), so the estimator
// runs on arrival stamps — the test paces progress events in real time at a
// constant 20 tps (20 tokens per event, 1 s apart = the spec's ≥1 s/request
// progress throttle) and asserts ±10% after 3 simulated seconds. All
// real-time bounds use test::latency slack.
TEST(test_tps_estimator) {
  StatusModel m;
  m.emit(start_ev("tp", "b"));
  // 12 progress events over ~3 simulated seconds at constant 20 tps:
  // 5 tokens every 250 ms (sleep is pacing, not an assertion bound).
  for (int i = 1; i <= 12; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    m.emit(EvRequestProgress{"tp", "b", static_cast<uint64_t>(5 * i)});
  }
  const double est = m.snapshot(util::now()).live[0].est_tps;
  CHECK_TRUE(est > 18.0 && est < 22.0);  // ±10% of 20 tps @ 3 s

  // burst → est spikes; subsequent paced events decay it monotonically toward
  // the true rate (window expiry drops the burst samples).
  m.emit(EvRequestProgress{"tp", "b", 2000});  // burst (dt≈0 → huge rate)
  const double peak = m.snapshot(util::now()).live[0].est_tps;
  CHECK_TRUE(peak > est);
  // pause LONGER than the 2 s window so burst samples expire…
  std::this_thread::sleep_for(std::chrono::milliseconds(2100));
  double prev = peak;
  for (int i = 0; i < 3; ++i) {
    m.emit(EvRequestProgress{"tp", "b", static_cast<uint64_t>(2000 + 5 * (i + 1))});
    const double d = m.snapshot(util::now()).live[0].est_tps;
    CHECK_TRUE(d < prev);  // decay after pause/burst
    prev = d;
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }

  // zero progress (cumulative tokens frozen) → estimate → 0
  const double before_zero = prev;
  for (int i = 0; i < 12; ++i) {
    m.emit(EvRequestProgress{"tp", "b", 2015});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  const double zeroed = m.snapshot(util::now()).live[0].est_tps;
  CHECK_TRUE(zeroed < before_zero / 10.0);  // EWMA × 0.7¹² ≈ ×0.014
}

// ---------------------------------------------------------------------------
// Console golden (status.md §3). Captured stderr, byte-exact after replacing
// the "[HH:MM:SS]" wall-clock token. Scenario is the jaguar/taddy topology
// (§3 example): gauge callback plays the C18 Router role (static table +
// lease counts tracked by the test), events drive everything else. DOWN age
// is deterministic because the injected `now` is taken from the same steady
// clock AFTER the events were emitted (+131 s → "2m11s").
TEST(test_console_golden) {
  StatusModel m;
  std::unordered_map<std::string, int> active;  // test-side Router lease counts
  m.set_pull_gauges([&active](StatusModel::Snapshot& s) {
    for (const char* name : {"jaguar", "taddy-1", "taddy-2"}) {
      StatusModel::BackendSnap b{};
      b.name = name;
      b.url = name == std::string("jaguar") ? "http://127.0.0.1:18001"
                                            : "http://127.0.0.1:18002";
      b.slots = name == std::string("jaguar") ? 2 : 1;
      b.active = active[name];
      s.backends.push_back(b);
    }
  });

  ConsoleStatusView::Config cfg;
  cfg.status_interval = Duration{10000};
  cfg.request_log = true;
  ConsoleStatusView view{cfg};

  StderrCapture cap;
  const TimePoint t0 = util::now();
  std::string prev;
  auto step = [&](TimePoint at, std::string& got) {
    view.render(at, m);
    const std::string all = norm_ts(cap.content());
    got = all.substr(prev.size());
    prev = all;
  };
  auto expect_step = [&](const char* label, const std::string& got,
                         const std::string& want) {
    CHECK_EQ(got, want);
    if (got != want) std::printf("  [%s] got: %s\n", label, got.c_str());
  };

  // 1) fully idle: nothing, ever (§3 dirty rule).
  std::string out;
  step(t0, out);
  CHECK_EQ(out, std::string());
  step(t0 + Duration{100}, out);
  CHECK_EQ(out, std::string());

  // 2) transitions + trailing status line (first dirty tick).
  m.emit(EvBackendState{"jaguar", true, ""});
  m.emit(EvBackendState{"taddy-1", true, ""});
  m.emit(EvBackendState{"taddy-2", true, ""});
  step(t0 + Duration{1000}, out);
  expect_step("s2", out,
              "[HH:MM:SS] backend jaguar UP\n"
              "[HH:MM:SS] backend taddy-1 UP\n"
              "[HH:MM:SS] backend taddy-2 UP\n"
              "[HH:MM:SS] status  jaguar \u25cf0/2 \u00b7 taddy-1 \u25cf0/1 \u00b7 taddy-2 \u25cf0/1"
              " | q:0 bind:0 clients:0\n");
  CHECK_TRUE(is_ts_at(cap.content(), 0));  // real ts token present pre-norm

  // 3) starts produce NO console lines (DEBUG-only §3) and the interval is
  //    not due → total silence; live t/s shows 0.0 (no progress samples).
  m.emit(start_ev("p3f9a12c", "jaguar", 4096));
  m.emit(start_ev("p8ac1fe", "jaguar", 4096));
  m.emit(start_ev("p2b2c9d4", "taddy-1", 1024));
  active["jaguar"] = 2;
  active["taddy-1"] = 1;
  m.emit(EvRequestProgress{"p3f9a12c", "jaguar", 231});
  m.emit(EvRequestProgress{"p8ac1fe", "jaguar", 98});
  m.emit(EvRequestProgress{"p2b2c9d4", "taddy-1", 55});
  step(t0 + Duration{2000}, out);
  expect_step("s3", out, std::string());  // interval 1 s < 10 s, no line kinds

  // 4) done + DOWN transition, then interval-due trailing status; DOWN age
  //    = injected now (taken after the events) + 131 s → "2m11s".
  m.emit(done_ev("p3f9a12c", "jaguar", 200, Duration{840}, Duration{12300}, 214, 17.4));
  active["jaguar"] = 1;
  m.emit(EvBackendState{"taddy-2", false, "connect refused"});
  const TimePoint t4 = util::now() + Duration{131000};
  step(t4, out);
  expect_step("s4", out,
              "[HH:MM:SS] done    p3f9a12c\u2192jaguar 200 ttft 0.84s dur 12.3s"
              " tok 214 tps 17.4\n"
              "[HH:MM:SS] backend taddy-2 DOWN (connect refused)\n"
              "[HH:MM:SS] status  jaguar \u25cf1/2 0.0 t/s [p8ac1fe 0.0t/s\u00b798t]"
              " \u00b7 taddy-1 \u25cf1/1 0.0 t/s [p2b2c9d4 0.0t/s\u00b755t]"
              " \u00b7 taddy-2 \u25cb0/1 DOWN 2m11s | q:0 bind:0 clients:0\n");

  // 5) bind line + final dones; interval not due yet → no status line.
  m.emit(EvSessionBound{"p77aa01", "taddy-2", "load"});
  m.emit(done_ev("p8ac1fe", "jaguar", 200, Duration{100}, Duration{1000}, 10, 10.0));
  active["jaguar"] = 0;
  m.emit(done_ev("p2b2c9d4", "taddy-1", 500, Duration{0}, Duration{0}, 0, 0.0));
  active["taddy-1"] = 0;
  step(t4 + Duration{200}, out);
  expect_step("s5", out,
              "[HH:MM:SS] bind    p77aa01\u2192taddy-2 reason:load\n"
              "[HH:MM:SS] done    p8ac1fe\u2192jaguar 200 ttft 0.1s dur 1s tok 10 tps 10.0\n"
              "[HH:MM:SS] done    p2b2c9d4\u2192taddy-1 500 ttft 0s dur 0s tok 0 tps 0.0\n");

  // 6) timeout + alert, then the trailing status line (interval due; shows
  //    the fully-idle result + DOWN age now 151 s → "2m31s").
  m.emit(EvQueueTimeout{"p12bc44e", "taddy-1", Duration{120000}});
  m.emit(EvAlert{"all_backends_down", util::LogLevel::Warn, "(3/3)"});
  step(t4 + Duration{20000}, out);
  expect_step("s6", out,
              "[HH:MM:SS] timeout p12bc44e queue=taddy-1 waited 120s \u2192 429\n"
              "[HH:MM:SS] warn    all_backends_down (3/3)\n"
              "[HH:MM:SS] status  jaguar \u25cf0/2 \u00b7 taddy-1 \u25cf0/1"
              " \u00b7 taddy-2 \u25cb0/1 DOWN 2m31s | q:0 bind:1 clients:0\n");

  // 7) the tuner's own actions (M7.1, decision #40): probe/trust/migrate/fit
  //    print unconditionally — no log-level query exists in the View API and
  //    the cadences (probe interval, trust latches, dwell-gated moves) cannot
  //    flood. The interval is due again → the trailing status line rides
  //    along; taddy-2's DOWN age is now 131+40 = 171 s → "2m51s".
  m.emit(EvTuneProbe{"jaguar", true, 62.5, 64, 1024, ""});
  m.emit(EvTuneProbe{"taddy-1", false, 0.0, 0, 7, "connect refused"});
  m.emit(EvTuneTrust{"jaguar", true, 5.2});
  m.emit(EvTuneMigrate{"p12bc44effee", "taddy-1", "jaguar", 1.4});
  m.emit(EvTuneFit{"jaguar", true, 1.0, 0.4});
  step(t4 + Duration{40000}, out);
  expect_step("s7", out,
              "[HH:MM:SS] probe   jaguar 62.5 t/s (64 tok, 1024 ms)\n"
              "[HH:MM:SS] probe   taddy-1 FAILED (connect refused)\n"
              "[HH:MM:SS] trust   jaguar up (n_eff 5.2)\n"
              "[HH:MM:SS] migrate p12bc44e taddy-1\u2192jaguar x1.4\n"
              "[HH:MM:SS] fit     jaguar a1=1.0 a2=0.4\n"
              "[HH:MM:SS] status  jaguar \u25cf0/2 \u00b7 taddy-1 \u25cf0/1"
              " \u00b7 taddy-2 \u25cb0/1 DOWN 2m51s | q:0 bind:1 clients:0\n");

  // 8) fully idle after the trailing line → at most that one trailing line,
  //    then nothing across later ticks (§3).
  step(t4 + Duration{60000}, out);
  CHECK_EQ(out, std::string());
  step(t4 + Duration{80000}, out);
  CHECK_EQ(out, std::string());
}

// --no-request-log: done lines suppressed, transitions/timeout still INFO/WARN.
TEST(test_console_no_request_log) {
  StatusModel m;
  ConsoleStatusView::Config cfg;
  cfg.status_interval = Duration{10000};
  cfg.request_log = false;
  ConsoleStatusView view{cfg};
  StderrCapture cap;
  m.emit(done_ev("p1", "b", 200, Duration{10}, Duration{100}, 5, 4.0));
  m.emit(EvBackendState{"b", false, "io error"});
  view.render(util::now(), m);
  const std::string out = norm_ts(cap.content());
  CHECK_EQ(out,
           "[HH:MM:SS] backend b DOWN (io error)\n"
           "[HH:MM:SS] status  b \u25cb0/0 DOWN 0s | q:0 bind:0 clients:0\n");
}

// ---------------------------------------------------------------------------
// JSONL event stream (status.md §3): one JSON object per line; the KEY SET IN
// INSERTION ORDER is the frozen out-of-process dashboard contract.
TEST(test_jsonl_schema) {
  StatusModel m;
  JsonlEventView view;
  StderrCapture cap;

  const std::string full_id = "p3f9a12c-full-session-id-not-truncated";
  m.emit(EvBackendState{"jaguar", false, "connect refused"});
  m.emit(EvRequestStart{full_id, "jaguar", "completion", false, 2048});
  m.emit(EvRequestProgress{full_id, "jaguar", 17});
  m.emit(done_ev(full_id, "jaguar", 200, Duration{840}, Duration{12300}, 214, 17.4));
  m.emit(EvQueue{"", 2});
  m.emit(EvQueueTimeout{"p12", "taddy-1", Duration{120000}});
  m.emit(EvAlert{"erase_failed", util::LogLevel::Error, "slots: 500"});
  m.emit(EvSessionBound{full_id, "jaguar", "prefix"});
  m.emit(EvSessionEvicted{"p12", "jaguar", "ttl"});
  view.render(util::now(), m);

  const std::string raw = cap.content();
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos < raw.size()) {
    size_t nl = raw.find('\n', pos);
    if (nl == std::string::npos) nl = raw.size();
    if (nl > pos) lines.emplace_back(raw.substr(pos, nl - pos));
    pos = nl + 1;
  }
  CHECK_EQ(lines.size(), 9u);

  auto keys_of = [](const json::Value& v) {
    std::string k;
    for (const auto& kv : v.items()) {
      if (!k.empty()) k += ',';
      k += kv.first;
    }
    return k;
  };
  // NOTE: ts values are wall-clock (platform-varying); every line's ts must
  // be a "…Z" ISO8601 string — checked; values not pinned.
  const char* want_keys[9] = {
      "ts,ev,name,healthy,detail",
      "ts,ev,session,backend,kind,stream,req_bytes",
      "ts,ev,session,backend,tokens",
      ("ts,ev,session,backend,status,ttft_ms,dur_ms,tokens,tps,client_aborted,"
       "upstream_failed,retried,prompt_n,prompt_ms,cache_n,k_admit,k_end"),
      "ts,ev,backend,depth",
      "ts,ev,session,backend,waited_ms",
      "ts,ev,code,severity,detail",
      "ts,ev,session,backend,reason",
      "ts,ev,session,backend,reason",
  };
  static const char* const ev_names[9] = {"backend", "start", "progress",
                                          "done",    "queue", "timeout",
                                          "alert",   "bind",  "evict"};
  for (size_t i = 0; i < lines.size() && i < 9; ++i) {
    const json::Value v = parse_json_str(lines[i]);
    CHECK_TRUE(v.is_object());
    const std::string ks = keys_of(v);
    CHECK_EQ(ks, std::string(want_keys[i]));
    const std::string ts = std::string(v.at("ts").as_string());
    CHECK_TRUE(ts.size() == 20 && ts.back() == 'Z' && ts[10] == 'T');
    CHECK_EQ(v.at("ev").as_string(), std::string(ev_names[i]));
  }
  {  // spot-check values (frozen spellings + FULL session id on done §3)
    const json::Value d = parse_json_str(lines[3]);
    CHECK_EQ(d.at("session").as_string(), std::string(full_id));
    CHECK_EQ(d.at("status").as_int(), 200);
    CHECK_EQ(d.at("ttft_ms").as_int(), 840);
    CHECK_EQ(d.at("dur_ms").as_int(), 12300);
    // C7c perf fields exist with not-reported defaults (done_ev never sets
    // them): pins the five new keys' TYPES, not just their names.
    CHECK_EQ(d.at("prompt_n").as_int(-7), int64_t{-1});
    CHECK(d.at("prompt_ms").is_number() && d.at("prompt_ms").as_double(0.0) == -1.0);
    CHECK_EQ(d.at("cache_n").as_int(-7), int64_t{-1});
    CHECK_EQ(d.at("k_admit").as_int(-7), int64_t{0});
    CHECK_EQ(d.at("k_end").as_int(-7), int64_t{0});
    CHECK_EQ(d.at("tokens").as_int(), 214);
  const json::Value a = parse_json_str(lines[6]);
    CHECK_EQ(a.at("severity").as_string(), std::string("error"));
    CHECK_EQ(a.at("code").as_string(), std::string("erase_failed"));
  }

  // exactly-once per view cursor: re-render adds nothing; one new event adds
  // exactly one line.
  const size_t before = raw.size();
  view.render(util::now(), m);
  CHECK_EQ(cap.content().size(), before);
  m.emit(EvBackendState{"jaguar", true, ""});
  view.render(util::now(), m);
  const std::string after = cap.content();
  CHECK_TRUE(after.size() > before);
  CHECK_EQ(after.substr(0, before), raw);
  const json::Value d2 = parse_json_str(after.substr(before));
  const std::string ev2 = std::string(d2.at("ev").as_string());
  CHECK_EQ(ev2, std::string("backend"));

  // malformed payloads stay valid JSON (doctrine: never crash, in-band)
  StatusModel mm;
  JsonlEventView vv;
  StderrCapture cap2;
  mm.emit(EvAlert{"x", util::LogLevel::Info, std::string("quote\"nl\nbad\xFF" "byte")});
  vv.render(util::now(), mm);
  const std::string line2 = cap2.content();
  const json::Value v2 = parse_json_str(line2.substr(0, line2.find('\n')));
  CHECK_TRUE(v2.is_object());
  CHECK_EQ(v2.at("code").as_string(), std::string("x"));

  // M7.1 tuning audit (decision #40): the stamped start's nested `tune`
  // object and the four tuner-action events, key-sequence pinned like every
  // other record. The FIRST line is the freeze's proof: a start with an
  // unstamped tune_via emits exactly the pre-audit key list asserted above.
  StatusModel ta;
  JsonlEventView tv;
  StderrCapture cap3;
  EvRequestStart stamped;  // what the pipeline copies off a measured Lease
  stamped.session = full_id;
  stamped.backend = "jaguar";
  stamped.kind = "chat";
  stamped.stream = true;
  stamped.req_bytes = 512;
  stamped.tune_via = "belief";
  stamped.tune_runner = "taddy-1";
  stamped.tune_ratio = 1.42;
  stamped.tune_price = 61.5;
  stamped.tune_alt_hint = 40.0;
  stamped.tune_alt_rr = 55.0;
  stamped.tune_div_hint = true;
  stamped.tune_div_rr = true;
  ta.emit(stamped);
  EvRequestStart bare = stamped;  // a belief WITHOUT a rival: runner/ratio absent
  bare.tune_runner.clear();
  bare.tune_ratio = 0.0;
  bare.tune_div_rr = false;
  bare.tune_alt_rr = 0.0;
  ta.emit(bare);
  ta.emit(EvTuneProbe{"jaguar", true, 62.5, 64, 1024, ""});
  ta.emit(EvTuneProbe{"taddy-1", false, 0.0, 0, 7, "connect refused"});
  ta.emit(EvTuneTrust{"jaguar", true, 5.2});
  ta.emit(EvTuneMigrate{"p12", "taddy-1", "jaguar", 1.4});
  ta.emit(EvTuneFit{"jaguar", true, 1.0, 0.35});
  ta.emit(EvTuneFit{"taddy-1", false, 0.0, 0.0});
  // A PRICED KEEP last, so the lines above keep their pinned positions: the
  // record says the box was billed, not chosen, and carries nothing a keep did
  // not compare (no runner, no baselines).
  EvRequestStart keep = stamped;
  keep.tune_runner.clear();
  keep.tune_ratio = 0.0;
  keep.tune_alt_hint = 0.0;
  keep.tune_alt_rr = 0.0;
  keep.tune_div_hint = false;
  keep.tune_div_rr = false;
  keep.tune_price = 1.5;
  keep.tune_keep = true;
  ta.emit(keep);
  tv.render(util::now(), ta);
  const std::string raw3 = cap3.content();
  std::vector<std::string> tlines;
  pos = 0;
  while (pos < raw3.size()) {
    size_t nl = raw3.find('\n', pos);
    if (nl == std::string::npos) nl = raw3.size();
    if (nl > pos) tlines.emplace_back(raw3.substr(pos, nl - pos));
    pos = nl + 1;
  }
  CHECK_EQ(tlines.size(), 9u);
  const char* want_tune_keys[9] = {
      "ts,ev,session,backend,kind,stream,req_bytes,tune",
      "ts,ev,session,backend,kind,stream,req_bytes,tune",
      "ts,ev,backend,ok,tps,tokens,ms",
      "ts,ev,backend,ok,err",
      "ts,ev,backend,trusted,n_eff",
      "ts,ev,session,from,to,ratio",
      "ts,ev,backend,fitted,a1,a2",
      "ts,ev,backend,fitted",
      "ts,ev,session,backend,kind,stream,req_bytes,tune",
  };
  for (size_t i = 0; i < tlines.size() && i < 9; ++i) {
    const json::Value v = parse_json_str(tlines[i]);
    CHECK_EQ(keys_of(v), std::string(want_tune_keys[i]));
  }
  {
    // The full stamp: every field, nested under `tune` (never flat on the
    // record — the pre-audit keys keep their exact v0.5.0 positions).
    // NB: parse to a NAMED value first — at() and as_string() borrow, and
    // chaining off a temporary Value reads freed memory under ASan.
    const json::Value l0 = parse_json_str(tlines[0]);
    const json::Value& t = l0.at("tune");
    CHECK_EQ(t.at("via").as_string(), std::string("belief"));
    CHECK_EQ(t.at("runner").as_string(), std::string("taddy-1"));
    CHECK(t.at("ratio").as_double(0.0) == 1.42);
    CHECK(t.at("price").as_double(0.0) == 61.5);
    CHECK(t.at("alt_hint").as_double(0.0) == 40.0);
    CHECK(t.at("alt_rr").as_double(0.0) == 55.0);
    CHECK_TRUE(t.at("div_hint").as_bool(false));
    CHECK_TRUE(t.at("div_rr").as_bool(false));
    // No rival ⇒ no runner/ratio keys; an unpriced alternative ⇒ no alt key;
    // a false divergence ⇒ the flag is simply absent (a record states facts,
    // not non-facts — the alt_hint key only ever exists if a hint box was
    // priceable at all).
    const json::Value l1 = parse_json_str(tlines[1]);
    const json::Value& t2 = l1.at("tune");
    CHECK_TRUE(!t2.has("runner"));
    CHECK_TRUE(!t2.has("ratio"));
    CHECK_TRUE(!t2.has("alt_rr"));
    CHECK_TRUE(!t2.has("div_rr"));
    CHECK_TRUE(t2.has("price"));  // a stamp always prices its winner
    CHECK_TRUE(t2.has("alt_hint"));
    CHECK_TRUE(t2.at("div_hint").as_bool(false));
    // A CHOSEN row carries no `keep` key at all: the flag states that a keep
    // happened, and nothing happened.
    CHECK_TRUE(!t2.has("keep"));
    // A priced KEEP: the flag is the ONLY new key, and everything a keep did
    // not compare stays absent rather than zero-valued (a record states facts,
    // and "this box beat no rival" is not a fact about a box nobody contested).
    const json::Value l8 = parse_json_str(tlines[8]);
    const json::Value& t3 = l8.at("tune");
    CHECK_EQ(keys_of(t3), std::string("via,keep,price"));
    CHECK_TRUE(t3.at("keep").as_bool(false));
    CHECK(t3.at("price").as_double(0.0) == 1.5);
    CHECK_TRUE(!t3.has("runner"));
    CHECK_TRUE(!t3.has("ratio"));
    CHECK_TRUE(!t3.has("alt_hint"));
    CHECK_TRUE(!t3.has("alt_rr"));
    // probe: an adopted answer carries tps/tokens/ms; a failure carries err
    // and NO rate fields (there is no rate to claim).
    const json::Value p0 = parse_json_str(tlines[2]);
    CHECK_TRUE(p0.at("ok").as_bool(false));
    CHECK(p0.at("tps").as_double(0.0) == 62.5);
    CHECK_EQ(p0.at("tokens").as_int(-7), int64_t{64});
    CHECK_TRUE(!p0.has("err"));
    const json::Value p1 = parse_json_str(tlines[3]);
    CHECK_TRUE(!p1.at("ok").as_bool(true));
    CHECK_TRUE(!p1.has("tps"));
    CHECK_EQ(p1.at("err").as_string(), std::string("connect refused"));
    // migrate carries the FULL session id (§3 rule: truncation is a console
    // convenience, never an audit's) and the fit's unfit says only "fitted:false".
    const json::Value mg = parse_json_str(tlines[5]);
    CHECK_EQ(mg.at("session").as_string(), std::string("p12"));
    const json::Value f1 = parse_json_str(tlines[7]);
    CHECK_TRUE(!f1.at("fitted").as_bool(true));
    CHECK_TRUE(!f1.has("a1"));
  }
}

// The five load windows are the only values in this document whose number
// depends on WHEN the events arrived: emit() stamps arrivals with util::now()
// (the frozen event signature carries no time), so every event here lands a few
// microseconds from its neighbour and each window reads Σtokens·e^-ε/tau/tau for
// an ε the scheduler owns. Pinning that byte-exact would pin this machine's
// thread scheduling. What IS pinned is that they are present, in place, in order
// and numeric; what they MEAN — a steady fleet reading true, silence decaying
// with no timer, a peak counted in whole seconds, the fleet equal to the sum of
// its backends — is pinned to the last digit against instants a test writes
// down, in test_status_load.cpp.
std::string norm_rates(std::string s) {
  static const char* keys[] = {"\"tps_smooth\":", "\"tps_15s\":", "\"tps_1m\":",
                               "\"tps_5m\":",
                               "\"tps_15m\":", "\"tps_peak\":"};
  for (const char* k : keys) {
    const std::string key{k};
    size_t pos = 0;
    while ((pos = s.find(key, pos)) != std::string::npos) {
      size_t v = pos + key.size();
      size_t e = v;
      while (e < s.size() && s[e] != ',' && s[e] != '}' && s[e] != ']') ++e;
      s.replace(v, e - v, "RATE");
      pos = v + 4;
    }
  }
  return s;
}

// ---------------------------------------------------------------------------
// /stats pinned field list (llmp-spec §5.3, shared golden across llmp
// variants — doctrine #6 "pinned lists, not prose"). Byte-exact after
// normalizing steady-clock epoch-seconds values (platform-varying BY
// DEFINITION — TimePoint is steady_clock; wall clock appears only in
// console/JSONL ts fields).
TEST(test_render_stats) {
  StatusModel m;
  m.set_pull_gauges([](StatusModel::Snapshot& s) {
    StatusModel::BackendSnap j{};
    j.name = "jaguar";
    j.url = "http://127.0.0.1:18001";
    j.slots = 2;
    j.active = 0;
    j.queued = 1;
    j.warm_holder = "pA1b2C3dX";
    j.erase_count = 7;
    j.oldest_lease_age_s = 0.0;
    // KV detail on ONE backend, off on the other: the golden then pins both the
    // row shape and the explanation-only shape, and the -1 sentinel that means
    // "the backend did not report n_cache" (a full cache and an unreported one
    // must not render the same).
    j.slots_state = "ok";
    j.slots_age_s = 0.4;
    j.slots_detail.push_back(StatusModel::SlotSnap{
        0, "processing", 4096, 512, 900, 128, true, false});
    j.slots_detail.push_back(
        StatusModel::SlotSnap{1, "idle", 4096, 0, -1, 0, false, false});
    // Identity read on ONE backend (v0.4): the golden pins the props object
    // shape; the other backend stays "pending" with no object, pinning the
    // vocabulary that explains an absent fingerprint.
    j.props_state = "ok";
    j.props_age_s = 1.5;
    j.props.build_info = "Strata 0.1.69";
    j.props.model_alias = "qwen3";
    j.props.total_slots = 4;
    j.props.n_ctx = 262144;
    j.props.vision = true;
    // Scoreboard read on the SAME backend (v0.4), and nothing on the other:
    // the golden then pins the metrics object's field list and order, the -1
    // "not said" sentinels INSIDE a present read (an idle box says tok_s and
    // nothing else — the gaps must render, not vanish), and the "off" word
    // with no object beside it.
    j.metrics_state = "ok";
    j.metrics_age_s = 3.0;
    j.metrics.live_state = "generating";
    j.metrics.live_queued = 0;
    j.metrics.live_running = 1;
    j.metrics.live_tok_s = 38.9;
    j.metrics.requests = 3127;
    j.metrics.reused = 385970102;
    j.metrics.conv_parks = 446;
    s.backends.push_back(j);
    StatusModel::BackendSnap t{};
    t.name = "taddy-2";
    t.url = "http://127.0.0.1:18002";
    t.slots = 1;
    s.backends.push_back(t);
    s.clients_active = 4;
    s.queue_depth = 3;
    s.queued_oldest_age_s = 2.5;
    s.bindings_total = 1;
  });
  m.emit(EvBackendState{"jaguar", true, ""});
  m.emit(EvBackendState{"taddy-2", false, "connect refused"});
  m.emit(start_ev("pA1b2C3dX", "jaguar", 2048));
  m.emit(EvRequestProgress{"pA1b2C3dX", "jaguar", 40});
  m.emit(done_ev("pA1b2C3dX", "jaguar", 200, Duration{500}, Duration{4000}, 80, 25.0));
  m.emit(EvSessionBound{"s1short", "jaguar", "prefix"});
  // A request still in flight at snapshot time: the live row is the dashboard's
  // core panel, so the golden must carry one (and it keeps `t_last` exercised).
  m.emit(start_ev("pFeedBeef9", "jaguar", 512));
  m.emit(EvRequestProgress{"pFeedBeef9", "jaguar", 12});

  const auto snap = m.snapshot(util::now());
  status::StatsRequest req;  // the renderer reads no clock (00-infra §1.1), so
  req.now = util::TimePoint{Duration{1234567}};  // the envelope is pinnable
  req.wall_now = 1700000000.25;
  req.meta.version = "9.9.9";
  req.meta.build = "Debug";
  req.meta.listen = "127.0.0.1:8108";
  req.meta.tune = "observe";
  req.meta.started = util::TimePoint{Duration{234567}};  // uptime 1000s
  req.meta.ui = true;
  req.meta.ui_slots = false;
  req.meta.ui_backend_metrics = true;  // a flag-on build showing a read
  req.meta.ui_interval_s = 1.0;
  req.meta.ui_slots_interval_s = 2.0;
  req.meta.ui_backend_metrics_interval_s = 10.0;
  req.events = m.events_since(0);  // the whole delivery ring, as ?since=0 asks
  const std::string body =
        norm_rates(norm_times(json::dump(render_stats(snap, req))));
  const std::string want =
      "{\"schema\":1,\"t\":TIME,\"wall_t\":1700000000.25,\"meta\":{\"version\":\"9.9.9\","
      "\"build\":\"Debug\",\"listen\":\"127.0.0.1:8108\",\"tune\":\"observe\","
      "\"uptime_s\":1000,\"ui\":true,\"ui_slots\":false,\"ui_interval_s\":1,"
      "\"ui_slots_interval_s\":2,\"ui_backend_metrics\":true,"
      "\"ui_backend_metrics_interval_s\":10,\"cost\":{\"usd_per_m_prompt\":1.5,"
      "\"usd_per_m_completion\":5,\"usd_per_m_cache_read\":0.15,"
      "\"basis\":\"mid-tier hosted API, Dec 2026 ($1.50/M prompt, "
      "$0.15/M cache read, $5.00/M completion)\"}},"
      "\"backends\":[{\"name\":\"jaguar\",\"url\":\"http://127.0.0.1:18001\",\"slots\":2,"
      "\"active\":0,\"queued\":1,\"healthy\":true,\"warm_holder\":\"pA1b2C3dX\","
      "\"last_error\":\"\",\"down_since\":0,\"tps_now\":0,\"tok_per_s_ewma\":25,"
      "\"tps_smooth\":RATE,\"tps_15s\":RATE,\"tps_1m\":RATE,\"tps_5m\":RATE,\"tps_15m\":RATE,"
      "\"tps_peak\":RATE,\"erase_count\":7,\"oldest_lease_age_s\":0,"
      "\"slots_state\":\"ok\",\"slots_age_s\":0.4,\"slots_note\":\"\","
      "\"slots_detail\":[{\"id\":0,\"state\":\"processing\",\"n_ctx\":4096,\"n_prompt\":512,"
      "\"n_cache\":900,\"n_predict\":128,\"cache_prompt\":true},{\"id\":1,"
      "\"state\":\"idle\",\"n_ctx\":4096,\"n_prompt\":0,\"n_cache\":-1,\"n_predict\":0,"
      "\"cache_prompt\":false}],\"props_state\":\"ok\",\"props_age_s\":1.5,\"props_note\":\"\","
      "\"props\":{\"build_info\":\"Strata 0.1.69\",\"model_alias\":\"qwen3\",\"total_slots\":4,"
      "\"n_ctx\":262144,\"vision\":true,\"sleeping\":false},\"metrics_state\":\"ok\",\"metrics_age_s\":3,"
      "\"metrics_note\":\"\",\"metrics\":{\"live_state\":\"generating\",\"live_queued\":0,"
      "\"live_running\":1,\"live_waiting\":-1,\"live_admitting\":-1,\"live_outside_slots\":-1,"
      "\"live_tok_s\":38.9,\"requests\":3127,\"prompt_tokens\":-1,\"reused\":385970102,"
      "\"output_tokens\":-1,\"prompt_ms\":-1,\"decode_ms\":-1,\"conv_requests_reused\":-1,"
      "\"conv_reused_tokens\":-1,\"conv_parks\":446,\"conv_restores\":-1,\"conv_evictions\":-1,"
      "\"conv_bytes\":-1,\"conv_budget_mib\":-1},\"totals\":{\"requests\":1,\"requests_timed\":0,"
      "\"tokens_in\":0,\"tokens_out\":80,\"tokens_cached\":0,\"cache_hit\":-1,"
      "\"head_avg_s\":0.5,\"usd_priced\":0.0004,\"peak_active\":1}},{\"name\":\"taddy-2\","
      "\"url\":\"http://127.0.0.1:18002\",\"slots\":1,\"active\":0,\"queued\":0,"
      "\"healthy\":false,\"warm_holder\":\"\",\"last_error\":\"connect refused\","
      "\"down_since\":TIME,\"tps_now\":0,\"tok_per_s_ewma\":0,\"tps_smooth\":RATE,\"tps_15s\":RATE,"
      "\"tps_1m\":RATE,\"tps_5m\":RATE,\"tps_15m\":RATE,\"tps_peak\":RATE,"
      "\"erase_count\":0,\"oldest_lease_age_s\":0,\"slots_state\":\"off\","
      "\"slots_age_s\":-1,\"slots_note\":\"\",\"props_state\":\"pending\",\"props_age_s\":-1,"
      "\"props_note\":\"\",\"metrics_state\":\"off\",\"metrics_age_s\":-1,\"metrics_note\":\"\","
      "\"totals\":{\"requests\":0,"
      "\"requests_timed\":0,\"tokens_in\":0,\"tokens_out\":0,\"tokens_cached\":0,"
      "\"cache_hit\":-1,\"head_avg_s\":-1,\"usd_priced\":0,\"peak_active\":0}}],"
      "\"bindings\":1,\"queue_depth\":3,\"requests_in_flight\":1,\"clients_active\":4,"
      "\"queued_oldest_age_s\":2.5,\"fleet\":{\"tps_now\":0,\"tps_smooth\":RATE,\"tps_15s\":RATE,"
      "\"tps_1m\":RATE,\"tps_5m\":RATE,\"tps_15m\":RATE,\"tps_peak\":RATE,"
      "\"totals\":{\"requests\":1,\"requests_timed\":0,\"tokens_in\":0,\"tokens_out\":80,"
      "\"tokens_cached\":0,\"cache_hit\":-1,\"head_avg_s\":0.5,\"usd_priced\":0.0004,"
      "\"peak_active\":1}},\"live\":[{\"session\":\"pFeedBeef9\",\"backend\":\"jaguar\","
      "\"kind\":\"chat\",\"stream\":true,\"t_start\":TIME,\"t_last\":TIME,\"tokens\":12,"
      "\"req_bytes\":512,\"est_tps\":0}],\"bindings_view\":[{\"session\":\"s1short\","
      "\"backend\":\"jaguar\",\"depth\":1,\"last_seen\":TIME}],"
      "\"recent\":[{\"t_start\":TIME,\"t_head\":TIME,\"t_first_token\":TIME,"
      "\"t_end\":TIME,\"session\":\"pA1b2C3d\",\"backend\":\"jaguar\",\"req_bytes\":2048,"
      "\"resp_bytes\":0,\"sse_events\":80,\"status\":200,\"client_aborted\":false,"
      "\"upstream_failed\":false,\"retried\":false,\"tps\":25}],\"events\":[{\"seq\":1,"
      "\"t\":TIME,\"ev\":\"backend\",\"name\":\"jaguar\",\"healthy\":true,\"detail\":\"\"},"
      "{\"seq\":2,\"t\":TIME,\"ev\":\"backend\",\"name\":\"taddy-2\",\"healthy\":false,"
      "\"detail\":\"connect refused\"},{\"seq\":3,\"t\":TIME,\"ev\":\"start\","
      "\"session\":\"pA1b2C3dX\",\"backend\":\"jaguar\",\"kind\":\"chat\",\"stream\":true,"
      "\"req_bytes\":2048},{\"seq\":4,\"t\":TIME,\"ev\":\"progress\","
      "\"session\":\"pA1b2C3dX\",\"backend\":\"jaguar\",\"tokens\":40},{\"seq\":5,\"t\":TIME,"
      "\"ev\":\"done\",\"session\":\"pA1b2C3dX\",\"backend\":\"jaguar\",\"status\":200,"
      "\"ttft_ms\":500,\"dur_ms\":4000,\"tokens\":80,\"tps\":25,\"client_aborted\":false,"
      "\"upstream_failed\":false,\"retried\":false,\"prompt_n\":-1,\"prompt_ms\":-1,"
      "\"cache_n\":-1,\"k_admit\":0,\"k_end\":0},{\"seq\":6,\"t\":TIME,\"ev\":\"bind\","
      "\"session\":\"s1short\",\"backend\":\"jaguar\",\"reason\":\"prefix\"},{\"seq\":7,"
      "\"t\":TIME,\"ev\":\"start\",\"session\":\"pFeedBeef9\",\"backend\":\"jaguar\","
      "\"kind\":\"chat\",\"stream\":true,\"req_bytes\":512},{\"seq\":8,\"t\":TIME,"
      "\"ev\":\"progress\",\"session\":\"pFeedBeef9\",\"backend\":\"jaguar\",\"tokens\":12}],"
      "\"capabilities\":[]}";
  if (body != want) std::printf("  stats got: %s\n", body.c_str());
  CHECK_EQ(body, want);  // exact §5.3 field list: all present, no extras,
                         // stable order

  {  // empty snapshot — fully byte-exact golden, envelope included: the
     // renderer reads no clock, so with a default StatsRequest every value in
     // the document is a constant.
    StatusModel e;
    const auto es = e.snapshot(util::now());
    const std::string empty = json::dump(render_stats(es, status::StatsRequest{}));
    CHECK_EQ(empty,
             std::string("{\"schema\":1,\"t\":0,\"wall_t\":0,\"meta\":{\"version\":\"\",\"build\":\"\",\"listen\":\"\","
                         "\"tune\":\"\",\"uptime_s\":0,\"ui\":false,\"ui_slots\":false,\"ui_interval_s\":0,"
                         "\"ui_slots_interval_s\":0,\"ui_backend_metrics\":false,"
                         "\"ui_backend_metrics_interval_s\":0,\"cost\":{\"usd_per_m_prompt\":1.5,"
                         "\"usd_per_m_completion\":5,\"usd_per_m_cache_read\":0.15,"
                         "\"basis\":\"mid-tier hosted API, Dec 2026 ($1.50/M prompt, "
                         "$0.15/M cache read, $5.00/M completion)\"}},"
                         "\"backends\":[],\"bindings\":0,\"queue_depth\":0,\"requests_in_flight\":0,"
                         "\"clients_active\":0,\"queued_oldest_age_s\":0,\"fleet\":{\"tps_now\":0,"
                         "\"tps_smooth\":0,\"tps_15s\":0,\"tps_1m\":0,\"tps_5m\":0,\"tps_15m\":0,\"tps_peak\":0,"
                         "\"totals\":{\"requests\":0,\"requests_timed\":0,\"tokens_in\":0,\"tokens_out\":0,"
                         "\"tokens_cached\":0,\"cache_hit\":-1,\"head_avg_s\":-1,\"usd_priced\":0,"
                         "\"peak_active\":0}},\"live\":[],\"bindings_view\":[],\"recent\":[],\"events\":[],"
                         "\"capabilities\":[]}"));
  }

  {  // ?view=core: the volatile subset only. Byte-exact on an empty model (so
     // the omitted sections are proved, not merely unasserted)…
    StatusModel e;
    const std::string core_empty =
        json::dump(render_stats(e.snapshot(util::now()), [] {
          status::StatsRequest r;
          r.full = false;
          return r;
        }()));
    CHECK_EQ(core_empty,
             std::string("{\"schema\":1,\"t\":0,\"wall_t\":0,\"backends\":[],\"bindings\":0,\"queue_depth\":0,"
                         "\"requests_in_flight\":0,\"clients_active\":0,\"queued_oldest_age_s\":0,"
                         "\"fleet\":{\"tps_now\":0,\"tps_smooth\":0,\"tps_15s\":0,\"tps_1m\":0,\"tps_5m\":0,\"tps_15m\":0,"
                         "\"tps_peak\":0,\"totals\":{\"requests\":0,\"requests_timed\":0,\"tokens_in\":0,"
                         "\"tokens_out\":0,\"tokens_cached\":0,\"cache_hit\":-1,\"head_avg_s\":-1,"
                         "\"usd_priced\":0,\"peak_active\":0}},\"live\":[],\"capabilities\":[]}"));
    // …and on a busy one, the same omissions with the volatile sections present.
    status::StatsRequest core;
    core.full = false;
    core.meta.version = "9.9.9";  // meta is full-view only
    core.events = m.events_since(0);
    const json::Value cv = parse_json_str(json::dump(render_stats(snap, core)));
    CHECK_FALSE(cv.has("meta") || cv.has("bindings_view") || cv.has("recent") ||
                cv.has("events"));
    CHECK_TRUE(cv.has("backends") && cv.has("live") && cv.has("capabilities"));
    CHECK_TRUE(cv.at("live").size() == 1);
    CHECK_TRUE(cv.at("requests_in_flight").as_int() == 1);
  }

  {  // belt & braces: every pinned §5.3 name parses out of the body
    const json::Value v = parse_json_str(json::dump(render_stats(snap, req)));
    CHECK_TRUE(v.has("schema") && v.has("t") && v.has("wall_t") && v.has("meta"));
    CHECK_TRUE(v.has("backends") && v.has("bindings") && v.has("queue_depth"));
    CHECK_TRUE(v.has("requests_in_flight") && v.has("clients_active"));
    CHECK_TRUE(v.has("queued_oldest_age_s") && v.has("bindings_view"));
    CHECK_TRUE(v.has("recent") && v.has("live") && v.has("events"));
    CHECK_TRUE(v.has("capabilities"));
    // The v0.3 aggregate stats (§5.3): the load windows and the ledger, at the
    // root AND on every backend, both above the ?view=core cut so a tick frame
    // carries them (asserted below). And the document says WHICH rate made
    // usd_priced, so the figure is checkable by whoever reads it.
    CHECK_TRUE(v.has("fleet") && v.at("fleet").has("totals"));
    CHECK_TRUE(v.at("meta").has("cost"));
    {
      const json::Value f = v.at("fleet");
      CHECK_TRUE(f.at("tps_now").is_number() && f.at("tps_1m").is_number() &&
                 f.at("tps_15m").is_number() && f.at("tps_peak").is_number());
      CHECK_TRUE(f.at("totals").at("requests").is_int());
      CHECK_TRUE(f.at("totals").at("requests").as_int() == 1);
      CHECK_TRUE(f.at("totals").at("tokens_out").as_int() == 80);
      CHECK_TRUE(v.at("meta").at("cost").at("usd_per_m_completion").as_double() == 5.0);
    }
    CHECK_TRUE(v.at("schema").is_int() && v.at("schema").as_int() == 1);
    // The envelope pins are asserted here (norm_times folded "t" into TIME):
    // ages are computed as t - stamp, so a wrong base silently ages everything.
    CHECK_TRUE(v.at("t").as_double() > 1234.5 && v.at("t").as_double() < 1234.6);
    CHECK_TRUE(v.at("wall_t").as_double() > 1700000000.2);
    const json::Value meta = v.at("meta");
    CHECK_EQ(std::string(meta.at("version").as_string()), "9.9.9");
    CHECK_EQ(std::string(meta.at("tune").as_string()), "observe");
    CHECK_TRUE(meta.at("uptime_s").as_double() == 1000.0);
    CHECK_TRUE(meta.at("ui").as_bool());
    CHECK_FALSE(meta.at("ui_slots").as_bool());
    CHECK_TRUE(v.at("backends").size() == 2);
    const json::Value b = v.at("backends").at(static_cast<size_t>(0));
    CHECK_TRUE(b.has("name") && b.has("url") && b.has("slots") && b.has("active"));
    CHECK_TRUE(b.has("queued") && b.has("healthy") && b.has("warm_holder"));
    CHECK_TRUE(b.has("last_error") && b.has("down_since") && b.has("tps_now"));
    CHECK_TRUE(b.has("tok_per_s_ewma") && b.has("erase_count"));
    CHECK_TRUE(b.has("oldest_lease_age_s"));  // stall gauges (§17e) — both
    CHECK_TRUE(v.has("queued_oldest_age_s")); // pinned present
    CHECK_TRUE(b.at("healthy").is_bool());
    CHECK_TRUE(b.at("tps_now").is_number() && b.at("erase_count").is_int());
    CHECK_TRUE(b.has("totals") && b.at("totals").at("tokens_out").as_int() == 80);
    CHECK_TRUE(b.at("totals").at("requests_timed").as_int() == 0);
    CHECK_TRUE(b.at("totals").at("cache_hit").as_double() == -1.0);  // no timings
    CHECK_TRUE(b.at("totals").at("head_avg_s").as_double() == 0.5);
    CHECK_TRUE(v.at("capabilities").size() == 0);  // monitor-only in v0.3

    // The live row, and the event ring with its delivery cursor.
    REQUIRE(v.at("live").size() == 1);
    const json::Value lr = v.at("live").at(static_cast<size_t>(0));
    CHECK_EQ(std::string(lr.at("session").as_string()), "pFeedBeef9");  // FULL id (§3)
    CHECK_EQ(std::string(lr.at("backend").as_string()), "jaguar");
    CHECK_EQ(std::string(lr.at("kind").as_string()), "chat");
    CHECK_TRUE(lr.at("stream").as_bool());
    CHECK_TRUE(lr.at("tokens").as_int() == 12);
    CHECK_TRUE(lr.at("req_bytes").as_int() == 512);
    CHECK_TRUE(lr.has("t_start") && lr.has("t_last") && lr.has("est_tps"));
    CHECK_TRUE(v.at("events").size() == 8);
    CHECK_TRUE(v.at("events").at(static_cast<size_t>(0)).at("seq").as_int() == 1);
    CHECK_EQ(std::string(v.at("events").at(static_cast<size_t>(0)).at("ev").as_string()), "backend");
    CHECK_EQ(std::string(v.at("events").at(static_cast<size_t>(7)).at("ev").as_string()), "progress");
  }

  {  // render_event: the /stats events[] entry IS the JSONL record shape plus
     // seq/t — one field mapping serving both contracts (status.md §3/§5.3).
    const json::Value e =
        render_event(42, util::TimePoint{Duration{5000}},
                     EvAlert{"all_backends_down", util::LogLevel::Warn, "0 of 2 up"});
    CHECK_EQ(json::dump(e),
             std::string("{\"seq\":42,\"t\":5,\"ev\":\"alert\",\"code\":"
                         "\"all_backends_down\",\"severity\":\"warn\",\"detail\":"
                         "\"0 of 2 up\"}"));
  }

  {  // the event cursor is honoured by the caller, not the renderer: since=0
     // hands the whole ring, since=<newest> hands nothing back.
    const auto all = m.events_since(0);
    CHECK_TRUE(all.size() == 8u);
    CHECK_TRUE(all.back().seq == 8u);
    CHECK_TRUE(m.events_since(8).empty());
    CHECK_TRUE(m.events_since(6).size() == 2u);
    CHECK_TRUE(m.events_since(99).empty());  // a cursor ahead of the ring is not
                                             // an error: the reader re-baselines
  }
}

TEST_MAIN()

# Module — status

Depends on: `util`, `json`. Consumed by: `core` (emitter), `proxy` (emitter),
`app` (wiring). May start as soon as util/json headers are frozen.

## 1. Role — Model-View-Controller for all observability

- **Model** = `StatusModel`: the single source of truth for observable runtime
  state (backend health, active/queued, live requests + t/s estimates, bindings,
  recent request history). Built from a stream of `StatusEvent`s; workers only
  ever *emit* events.
- **Views** consume the model: `ConsoleStatusView` (v1, human-readable),
  `JsonlEventView` (v1, `--log-json` — the future out-of-process dashboard
  contract), `StatsView` (renders `GET /stats` JSON). A future interactive
  dashboard / menu-bar app is **just another View** (in-process or JSONL-fed);
  no emitter-side changes.
- **Controller** in v1 = the CLI (flags). Future dashboard commands (drain
  backend, etc.) will enter through a reserved `Command` interface on the model;
  no commands implemented in v1.

All status reporting MUST go through this bus — nothing formats console output
inline from core/proxy/llamacpp.

## 2. Public API (frozen signatures)

### `<llmp/status/events.hpp>`
```cpp
namespace llmp::status {
struct EvBackendState  { std::string name; bool healthy; std::string detail; };
struct EvRequestStart  { std::string session, backend, kind /*chat|completion*/;
                         bool stream; uint64_t req_bytes; };
struct EvRequestProgress { std::string session, backend;
                           uint64_t tokens; /* cumulative SSE events */ };
struct EvRequestDone   { std::string session, backend; int status;
                         util::Duration ttft, dur; uint64_t tokens; double tps;
                         bool client_aborted, upstream_failed, retried;
                         // C7c raw perf signals (llmp-spec §5.4/§5.6, decision
                         // #33): upstream timings (-1/-1.0 = not reported) +
                         // llmp active-slot counts incl. self at admit/done.
                         // The JSONL `done` record carries all five.
                         int64_t prompt_n = -1; double prompt_ms = -1.0;
                         int64_t cache_n = -1; int k_admit = 0, k_end = 0; };
struct EvQueue         { std::string backend /* "" = global */; int depth; };
struct EvQueueTimeout  { std::string session, backend /* "" if global queue */;
                         util::Duration waited; };
struct EvAlert         { std::string code /* all_backends_down|erase_failed|
                                           slots_unsupported|evict_queue_overflow|
                                           probe_iteration_overrun|
                                           state_write_failed|
                                           perf_drift_suspect */,
                         util::LogLevel severity; std::string detail; };
                         // code list is SHARED across llmp variants (additive);
                         // the poll variant additionally produces loop_exception,
                         // loop_stall and bp_stall — reactor producers defined there
                         // (llmp-spec §5.4)
struct EvSessionBound  { std::string session, backend, reason /*prefix|load|spill*/; };
struct EvSessionEvicted{ std::string session, backend, reason /*ttl|lru|backend_down*/; };
using StatusEvent = std::variant<EvBackendState, EvRequestStart, EvRequestProgress,
                                 EvRequestDone, EvQueue, EvQueueTimeout, EvAlert,
                                 EvSessionBound, EvSessionEvicted>;

class StatusSink {                  // implemented by StatusModel
 public:
  virtual ~StatusSink() = default;
  virtual void emit(const StatusEvent&) = 0;   // never blocks (short lock),
};                                              // non-virtual helper: emit_noop()
class FanoutSink final : public StatusSink {   // event-bus COMPOSITION
 public:                                       // (decision #33): delivers to
  explicit FanoutSink(std::vector<StatusSink*>);  // all targets in order; the
};  // Targets not owned.                      // app mounts the perf tap
extern StatusSink& null_sink();     // default for tests/optional wiring
}
```

### `<llmp/status/model.hpp>`
```cpp
class StatusModel : public StatusSink {          // thread-safe
 public:
  struct LiveReq { std::string session, backend; uint64_t tokens;
                   double est_tps; util::TimePoint start, last_progress; };
  struct Record {  // request history entry — status OWNS this shape
                   // (llmp-spec §5.3); proxy supplies values via EvRequestDone
    util::TimePoint t_start, t_head, t_first_token, t_end;
    std::string session /* truncated */, backend;
    uint64_t req_bytes, resp_bytes, sse_events;
    int status; bool client_aborted, upstream_failed, retried; double tps;
  };
  struct BindingInfo { std::string session /* truncated */, backend;
                       size_t depth; util::TimePoint last_seen; };
  struct BackendSnap { std::string name, url; int slots, active, queued;
                       bool healthy; std::string warm_holder, last_error;
                       util::TimePoint last_ok, last_down_since /*epoch if up*/;
                       double tps_now;         // sum of live reqs on this backend
                       double tok_per_s_ewma;  // EWMA over completed records
                       uint64_t erase_count;   // via gauge pull (C18)
                       double oldest_lease_age_s; };  // longest-held active lease
                       // on this backend, 0 if none — stall observability,
                       // pinned §5.3 field list, pulled via C18 (Router::snapshot)
  struct Snapshot { std::vector<BackendSnap> backends;
                    std::vector<LiveReq> live;
                    std::vector<BindingInfo> bindings;  // newest last_seen first,
                                                        // cap 64 (total in count)
                    int clients_active;         // http::Server worker conns
                    int queue_depth, bindings_total, in_flight;
                    double queued_oldest_age_s; // head-of-queue waiter age,
                                                // global (C18 gauge; §5.3)
                    std::vector<Record> recent; // ring contents, newest first
                    util::TimePoint t; };
  void emit(const StatusEvent&) override;       // applies event to state
  Snapshot snapshot(util::TimePoint now) const;
  // gauges pulled (not pushed) at snapshot time — app wires providers:
  void set_pull_gauges(std::function<void(Snapshot&)>);
};
```

### `<llmp/status/view.hpp>`
```cpp
class View {
 public:
  virtual ~View() = default;
  virtual void render(util::TimePoint, StatusModel&) = 0;  // on view thread
};
class ConsoleStatusView : public View {
 public:
  struct Config { util::Duration status_interval; bool request_log; };
  ...   // emits the periodic status line + transition/done lines (format §3)
};
class JsonlEventView : public View { ... };      // one JSON object per event
json::Value render_stats(const StatusModel::Snapshot&);  // GET /stats body,
                                                          // llmp-spec §5.3 shape
```

### `<llmp/status/viewthread.hpp>`
```cpp
class ViewThread {   // owns one thread; wakes on model change or tick
 public:
  ViewThread(StatusModel&, std::vector<std::unique_ptr<View>>,
            util::Duration tick, std::atomic<bool>& stop);
  void start(); void join();
};
```
Views render on **their own thread** — console writes (blocking stderr,
flow-controlled terminals) must never stall request workers or the ticker.

## 3. Console format (pinned by golden tests)

```
[12:04:11] status  jaguar ●2/2 32.5 t/s [p3f9a12c 18.2t/s·231t | p8ac1fe 14.3t/s·98t] · taddy-1 ●1/1 11.9 t/s [p2b2c9d4 11.9t/s·55t] · taddy-2 ○0/1 DOWN 2m11s | q:1 bind:7 clients:3
[12:04:15] done    p3f9a12c→jaguar 200 ttft 0.84s dur 12.3s tok 214 tps 17.4
[12:05:02] backend taddy-2 DOWN (connect refused)
[12:06:03] backend taddy-2 UP
[12:06:03] bind    p77aa01→taddy-2 reason:load
[12:07:22] timeout p12bc44e queue=taddy-1 waited 120s → 429
[12:08:01] warn    all_backends_down (3/3)
```
- Status line emitted every `--status-interval` only when **dirty** (any live
  request, queue > 0, or state changed since last emission); fully idle → at
  most one trailing line.
- **No ANSI/escape codes unless `isatty(fileno(stderr))`** — no color, no
  CR-redraw, ever; console goldens are plain byte streams, and non-TTY
  (redirected/CI) output renders the same text as TTY output.
- `done` lines suppressed with `--no-request-log`; transitions and `status`
  lines are always INFO (transitions WARN when DOWN). `timeout` lines render
  `EvQueueTimeout` (WARN); `EvAlert` renders as `warn <code> <detail>` at the
  event's severity. Request-start lines only at DEBUG.
- `●` healthy / `○` unhealthy; session ids truncated to 8 chars (full id in
  `done` line JSON and `/stats`).
- JSONL mode (`--log-json`): **stderr becomes the JSONL event stream** — one
  JSON object per line, fully replacing human console lines (status/done/etc.
  are still rendered, but as JSON records). `--log-file` logging is unaffected
  (still `util::log` per `--log-level`). This stream identity is part of the
  out-of-process dashboard contract. Record shape:
  `{"ts":"2026-10-31T12:04:11Z","ev":"done","session":"p3f9a...",
  "backend":"jaguar","status":200,...}` — key set is the contract; additive
  changes only.

## 4. Behavior Notes

- `emit()`: apply event to model state under a short mutex hold (L4); notify the
  view thread condvar (notify inside the lock). Bounded everything: recent ring
  256 (reuse `util::FixedRing`), live map ≤ `--max-clients`.
- **Snapshot protocol (lock-order critical, llmp-spec §4.4):** `snapshot()`
  invokes pull-gauge callbacks (which take core-lock/server-lock) **before**
  acquiring L4, then merges into the snapshot under L4. Never call a gauge
  callback while holding L4 — that inverts the legal L3→L4 order against
  `emit()` and deadlocks. Pinned by
  `test_snapshot_vs_emit_deadlock` (two threads hammering snapshot/emit under
  TSan) and by the `DEBUG_LOCK_ORDER` held-set assertions.
- **t/s estimation** (approximation is explicitly acceptable):
  - live: from `EvRequestProgress` deltas — sliding 2 s window of
    (tokens, time) samples per live request, EWMA α=0.3; SSE events ≈ tokens
    (llama.cpp emits ~1 event/token);
  - finished: proxy passes `tps` already resolved — prefers the llama.cpp
    extension `timings.predicted_per_second` when the response carries it,
    else tokens/dur-after-first-token;
  - `tps_now` per backend = sum of its live requests' est_tps.
- Model handles out-of-order/late events gracefully (Done without Start →
  create+close ephemeral entry).
- `snapshot()` is the **only** read path (console, JSONL, /stats) — one shape,
  three consumers.
- No I/O in model; formatting only in views.

## 5. Acceptance Tests (BEFORE implementation)

`tests/status/` (fake clock; no network):
- `test_model_apply`: each event type mutates expected fields; Done-without-Start;
  ring wraparound; live-map cap; snapshot isolation (mutation after snapshot).
- `test_tps_estimator`: synthetic progress at constant 20 tps → estimate within
  ±10% after 3 simulated seconds; burst/pause decay; zero-progress → 0.
- `test_console_golden`: fixed snapshots → exact expected strings (§3), incl.
  DOWN duration rendering, idle suppression, dirty-only emission across ticks,
  `--no-request-log`.
- `test_jsonl_schema`: emitted lines parse with `llmp::json`, key set golden.
- `test_view_thread`: start/tick/stop join clean; render interval honored ±
  slack; blocking view (test double that sleeps 2 s) does not block `emit()`
  ≤ 50 ms.
- `test_snapshot_vs_emit_deadlock`: 2 threads hammer `snapshot()` and `emit()`
  (all event types incl. gauge-provider that takes a foreign mock lock) for
  100k iterations under TSan; 10 s watchdog; also runs the `DEBUG_LOCK_ORDER`
  held-set assertion that L4 is never held across a gauge callback.
- `test_render_stats`: output matches llmp-spec §5.3 field-by-field (pinned
  field list is SHARED across llmp variants — same golden file in both builds;
  includes `oldest_lease_age_s` and `queued_oldest_age_s`).

## 6. Agent Brief

You own `src/status/` and `tests/status/`. The event set is a **contract** —
additive changes OK with a note; renames/semantics changes need approval from the
core/proxy owners. Keep the model allocation-bounded (no unbounded growth under
any event storm — fuzz: 100k random events, assert memory bound + no deadlock).
The console view is the user's only window into llmp: make the status line
scannable at a glance; get format sign-off in review.

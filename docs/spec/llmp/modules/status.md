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
                         bool stream; uint64_t req_bytes;
                         EvRequestStart() = default;
                         EvRequestStart(std::string, std::string, std::string,
                                        bool, uint64_t);  // the PRE-AUDIT form: a
                                        // record built this way is BORN unstamped
                         // M7.1 placement audit (decision #40) — filled ONLY at
                         // --tune=measured, by named assignment from the
                         // pipeline's copy of the Lease's stamp. tune_via == ""
                         // ⇒ the record serializes byte-identically to its
                         // pre-audit form (the tier freeze is the existence rule).
                         std::string tune_via;     // "hot"|"belief"|"prior"
                         std::string tune_runner;  // second-best box ("" = none)
                         double tune_ratio = 0.0;  // winner ÷ second score
                         double tune_price = 0.0;  // winner's score = predicted t/s
                         double tune_alt_hint = 0.0;   // static-hint pick's price
                         double tune_alt_rr = 0.0;     // round-robin pick's price
                         bool tune_div_hint = false;   // a baseline would have
                         bool tune_div_rr = false; };  //  chosen another box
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
                         // (llmp-spec §5.4). slot_count_mismatch was RETIRED in
                         // v0.4.1: a /props total_slots that disagrees with the
                         // config is printed on the backend's card, not announced
                         // (modules/llamacpp.md §1) — a retired code is a
                         // subtraction no JSONL reader can trip over, since a
                         // reader that keys on codes ignores what never arrives.
struct EvSessionBound  { std::string session, backend, reason /*prefix|load|spill*/; };
struct EvSessionEvicted{ std::string session, backend, reason /*ttl|lru|backend_down*/; };
// M7.1 the tuning audit (decision #40): the tuner's own actions, emitted ONLY at
// --tune=measured. Low cadence by construction (probe cadence ≥5 s; trust/fit are
// ticker edge triggers; migrate only when the §7.1 veto moves a session), so they
// need no level gate and cannot flood. Field rules: probe carries tps/tokens/ms
// when ok and err when not (never both); fit carries a1/a2 only when fitted.
struct EvTuneProbe     { std::string backend; bool ok; double tps = 0.0;
                         int64_t tokens = 0; int64_t ms = 0; std::string err; };
struct EvTuneTrust     { std::string backend; bool trusted; double n_eff = 0.0; };
struct EvTuneMigrate   { std::string session, from, to; double ratio = 0.0; };
struct EvTuneFit       { std::string backend; bool fitted = false;
                         double a1 = 0.0, a2 = 0.0; };
using StatusEvent = std::variant<EvBackendState, EvRequestStart, EvRequestProgress,
                                 EvRequestDone, EvQueue, EvQueueTimeout, EvAlert,
                                 EvSessionBound, EvSessionEvicted,
                                 EvTuneProbe, EvTuneTrust, EvTuneMigrate,
                                 EvTuneFit>;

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
  struct BackendSnap { std::string name, url; int slots,
                       int active,   // requests RUNNING here right now, always a
                       // COUNT of a state and never a total accrued from events:
                       // the C18 lease count where the app pulls that gauge, the
                       // `live` sessions bound to the backend where it does not.
                       // An accrued Start/Done total was #14 — Start fires per
                       // attempt, Done once (§7.3), so a retried request kept a
                       // busy slot for the life of the process.
                       int queued;   // gauge PUSH (absolute depth), so it is
                       // self-correcting in a way a counter of events is not
                       bool healthy; std::string warm_holder, last_error;
                       util::TimePoint last_ok, last_down_since /*epoch if up*/;
                       double tps_now;         // sum of live reqs on this backend
                       double tok_per_s_ewma;  // EWMA over completed records
                       RateSnap rate;          // smoothed + 1/5/15 m tok/s, peak
                       Totals totals;          // since-start ledger (both §2.5)
                       uint64_t erase_count;   // via gauge pull (C18)
                       double oldest_lease_age_s; };  // longest-held active lease
                       // on this backend, 0 if none — stall observability,
                       // pinned §5.3 field list, pulled via C18 (Router::snapshot)
  struct Snapshot { std::vector<BackendSnap> backends;
                    std::vector<LiveReq> live;
                    std::vector<BindingInfo> bindings;  // newest last_seen first,
                                                        // cap 64 (total in count)
                    int clients_active;         // connections OPEN TO llmp: the
                                                // http::Server workers, capped by
                                                // --max-clients, via C18. NOT the
                                                // backend pool — those are exactly
                                                // the per-backend `active` slots,
                                                // so counting both double-counts
                    int queue_depth, bindings_total, in_flight;
                    double queued_oldest_age_s; // head-of-queue waiter age,
                                                // global (C18 gauge; §5.3)
                    RateSnap fleet_rate;        // the fleet's own kernel: EQUAL to
                                                // the sum of backends[].rate for
                                                // the windows (a kernel is linear)
                    Totals fleet_totals;        // summed ledgers, except
                                                // peak_active = max of live.size()
                                                // seen at any admit (§2.5)
                    std::vector<Record> recent; // ring contents, newest first
                    util::TimePoint t; };
  void emit(const StatusEvent&) override;       // applies event to state
  Snapshot snapshot(util::TimePoint now) const;
  // gauges pulled (not pushed) at snapshot time — app wires providers:
  void set_pull_gauges(std::function<void(Snapshot&)>);

  // ---- delivery ring (v0.3): the reader-facing identity of an event -------
  // A bus event is a fact with no identity. Storing it assigns one: a monotonic
  // per-process `seq` (from 1) plus the arrival `t`. Every serialized event —
  // /stats `events[]`, --log-json, an SSE `event:` frame — is {seq, t, ev, …},
  // so a record cannot mean one thing in a log file and another on the wire.
  struct IndexedEvent { uint64_t seq; util::TimePoint t; StatusEvent ev; };
  std::vector<IndexedEvent> events_since(uint64_t seq) const;  // seq >, oldest
                                       // first; ring cap 1024 (§ status_internal)
  // Highest seq issued (0 = nothing yet). Lets a reader of the ring tell "you
  // are caught up" from "that cursor belongs to a PREVIOUS run of this process"
  // — seq restarts at 1 on a restart, and resuming from a stale high number
  // would otherwise wait forever for events the reader already has.
  uint64_t events_newest() const;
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

// ---- the GET /stats document (llmp-spec §5.3) -----------------------------
// Display-only values only the app knows: status must not reach for build
// metadata or Options, so the renderer is handed them.
struct StatsMeta {
  std::string version, build;       // --version, build type
  std::string listen;               // "host:port" ACTUALLY bound (bind-0 ok)
  std::string tune;                 // off|observe|speed|load|cache
  util::TimePoint started{};        // uptime_s = now - started
  bool ui = false;                  // dashboard routes served (--no-ui ⇒ false)
  bool ui_slots = false;            // llama-server /slots polling enabled
  double ui_interval_s = 0.0;       // stream tick cadence
  double ui_slots_interval_s = 0.0; // KV poll cadence — a different knob, so a
                                    // different number (never reuse the tick)
};

// What the caller asked for. Time arrives injected (00-infra §1.1): the renderer
// reads NO clock, so a golden pins the whole document byte-for-byte — envelope
// and uptime included. `wall_now` is the one value that comes from outside the
// injected clock (util::wall_clock_epoch_seconds), because "what Unix time is
// this uptime stamp?" is a question only the app may answer.
struct StatsRequest {
  util::TimePoint now{};            // rendered as "t"
  double wall_now = 0.0;            // rendered as "wall_t"
  StatsMeta meta;
  // Per-event ring ALREADY READ from the model: §4 keeps the event stream a
  // separate read path from converged state, so the renderer takes it as given
  // rather than locking the model a second time.
  std::vector<StatusModel::IndexedEvent> events;
  bool full = true;                 // false (?view=core, every SSE tick) → the
                                    // volatile subset: no meta/recent/events
};

json::Value render_stats(const StatusModel::Snapshot&,
                         const StatsRequest&);   // the whole document (§5.3)
json::Value render_event(uint64_t seq, util::TimePoint t,
                         const StatusEvent&);    // one events[] entry / SSE frame
```

`render_stats` and `render_event` share ONE field mapping (`event_fields()`): a
`{seq,t,ev,…}` record is produced identically whether it is arriving in the
catch-up section of a document or pushed as its own frame, so a dashboard cannot
see a session bind one way on connect and another way a second later. Numbers go
through the same canonicalizing dump→parse round trip in both paths, so `t`
renders as `5` in an envelope and not `5.0` in one and `5` in the other.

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


### 2.5 `<llmp/status/aggregate.hpp>` (v0.3)

The two value types the snapshot exposes, and the only place either is computed.
No clock, no thread, no lock: every method takes the instant it describes.

```cpp
class Throughput {                       // top's load averages, for tokens
 public:
  static constexpr double kTauSmooth = 15.0, kTau1 = 60.0, kTau5 = 300.0,
                        kTau15 = 900.0;  // seconds
  static constexpr double kPeakBucketS = 1.0;
  static constexpr int kWinSeconds = 15;  // the MEASURED window (win), not a tau
  void add(util::TimePoint t, uint64_t tokens);          // ARRIVALS, deduplicated
  double smooth/m1/m5/m15(util::TimePoint now) const;    // avg(now, tau)
  double avg(util::TimePoint now, double tau_s) const;   // 0 for an unknown tau
  double win(util::TimePoint now) const;  // ∑ tokens / 15 over the last 15
                                          // COMPLETE seconds: counted, not decayed
  double peak() const;                    // best 1 s since start
};     // avg()/win() are const: a read never mutates
struct Totals { uint64_t requests, requests_timed,
                tokens_in,      // prompt ASKED FOR: prompt_n + cache_n (§2.5)
                tokens_out,
                tokens_cached;  // ⊆ tokens_in: asked for, served from KV cache
                uint64_t head_n; double head_sum_s;   // mean = sum/n, NOT per-request
                int64_t peak_active;                  // high-water, not a sum
                double head_avg_s() const;  // -1 when head_n == 0: NOT measured
                double cache_hit() const;   // -1 when tokens_in == 0: NOT zero;
                                            // ≤ 1 by construction, see §2.5
                Totals& operator+=(const Totals&); }; // peak_active is max, tokens add
struct Cost { static constexpr double kUsdPerMPrompt = 1.5, kUsdPerMCompletion = 5.0;
              static constexpr double kCacheReadRatio = 0.10;  // pinned to the
              static constexpr double kUsdPerMCacheRead = 0.15; // literals: see .hpp
              static constexpr const char* kBasis;    // printed beside every figure
              static double usd_priced(const Totals&); // the ONLY rate, on purpose
};
```

`head_avg_s` is a mean of `ttft` (time to the upstream response HEAD), because the
C8 fact set carries no first-token stamp — llmp-spec §5.6. The dashboard labels it
"first tok" and the ledger names the field that supplies it: `t_head − t_start`.

`Throughput` keeps Σ tokens·e^-(t_last − t_i)/tau per window, so the value is the
kernel evaluated at the newest arrival and a read at `now > t_last` multiplies in
the remaining decay. `now <= t_last` returns the undecayed sum, which is what makes
`avg()` monotone in the read instant and stops a stale snapshot's stamp from
inflating a rate. `peak()` counts whole `kPeakBucketS` buckets: the divisor is the
bucket's width, never the elapsed time the tokens took, so a chunk flush is a
100 tok/s second and not a 10 000 tok/s one.

`win(now)` is the fourth kind of figure, and it exists because the kernels' best
property is a dashboard's worst one. An exponential kernel never stops counting: a
fleet that went silent still reads 37% of busy after one τ and 5% after three, on
the page and in `curl /stats`, for as long as anyone cares to look. For a load
average that is the point — top does the same, and `tps_1m/5m/15m` are labelled as
load averages for exactly that reason — but for a PLOT of what the fleet is doing it
is a line that climbs away from a stopped fleet. `tps_15s` therefore counts instead
of decaying: `∑ tokens / 15` over the last `kWinSeconds` **complete** seconds, from a
ring of `kWinSeconds + 2` buckets indexed by absolute second (mod the ring).

 - **Complete seconds, so the divisor is a constant.** Dividing by "14 s plus how
   far into this second we are" is more current and is a trap: llmp's arrivals are
   one lump per second per stream (`EvRequestProgress` is throttled), so the open
   bucket is systematically EMPTY, and a flat 20 tok/s fleet sawtooths between 20.0
   and 18.7 once a second — a comb drawn by the meter's own bookkeeping. Left out
   instead, every bucket the window reads covers the same span and the reading is
   20.0 EXACTLY at any read instant (test_status_load asserts equality, not a
   tolerance) where the kernels read ~3% under from their lump bias.
 - **Buckets are stamped, never cleared.** A slot counts when its stamp is the
   second being read; a stale slot is simply not selected, and the next arrival to
   that second reuses it. So `win()` keeps the kernels' most important property — no
   timer, no monitoring thread, nothing has to tick for an idle fleet to read 0 — and
   reaches exactly 0 within 16 s of the last arrival instead of asymptotically.
 - **Linear, for a different reason.** The kernels are linear because they are
   memoryless; `win()` is linear because bucket ids are ABSOLUTE seconds, so one
   arrival is filed under the same id by a backend's meter and by the fleet's, and
   one constant divisor is applied to both. `fleet.tps_15s` is still the sum of the
   backends', which is what lets the page add per-backend figures at all.
 - **It remembers a window, not a history.** 17 seconds of buckets, so a read of an
   instant further back than that reads 0 where a kernel would still answer. Every
   reader in llmp reads at `now` (a snapshot is taken at `now`, §4.4), and the
   kernels are the fields to read history with. The lag it does pay — an arrival
   appears at the next second boundary — is cheaper on a page refreshed once a second
   than a tail the operator has to know about.

`cache_hit()` is bounded by 1 by construction, which it was not at first: llama.cpp
reports `prompt_n` (tokens EVALUATED this turn) and `cache_n` (tokens served from
its KV cache) as SIBLINGS, so a warm turn reports `prompt_n = 0` and
`modules/perf.md` §5 already defines `cache_hit_ratio = cache_n / (prompt_n +
cache_n)`. Dividing `tokens_cached` by the evaluated count instead printed 3243% on
a warm real fleet. The dollars were wrong for the same reason in the other
direction: the ledger priced `prompt_n`, which a warm turn reports as 0, so a
4 000-token prompt came out nearly free. Fixing the denominator raised the next
question — what SHOULD a warm prompt cost? — and the answer is a split: the
whole prompt is billed, but the part the backend evaluated at the prompt rate
and the part it served from its cache at a cache-READ rate. 0.1x, because every
API that bills cache at all discounts it (OpenAI automatic ~0.5x, Anthropic
explicit reads 0.1x, the DeepSeek/Kimi/Qwen-style hosts of the open-weight
models a llama.cpp fleet mirrors at ~0.1x or less — and that last family is
both the nearest mechanism, transparent prefix reuse with no cache-writes to
bill, and the nearest catalog), and the rate is published in `meta.cost` rather
than implied. The figure is a QUOTE of rented cost, and the field and the
dashboard label now say `usd_priced` because that is what it is: the older
`usd_saved` promised a saving its own arithmetic never made.

## 3. Console format (pinned by golden tests)

```
[12:04:11] status  jaguar ●2/2 32.5 t/s [p3f9a12c 18.2t/s·231t | p8ac1fe 14.3t/s·98t] · taddy-1 ●1/1 11.9 t/s [p2b2c9d4 11.9t/s·55t] · taddy-2 ○0/1 DOWN 2m11s | q:1 bind:7 clients:3
[12:04:15] done    p3f9a12c→jaguar 200 ttft 0.84s dur 12.3s tok 214 tps 17.4
[12:05:02] backend taddy-2 DOWN (connect refused)
[12:06:03] backend taddy-2 UP
[12:06:03] bind    p77aa01→taddy-2 reason:load
[12:07:22] timeout p12bc44e queue=taddy-1 waited 120s → 429
[12:08:01] warn    all_backends_down (3/3)
[12:09:41] probe   taddy-1 41.7 t/s (32 tok, 767 ms)
[12:09:41] trust   taddy-1 up (n_eff 5.2)
[12:10:02] migrate p12bc44e jaguar→taddy-1 x1.6
[12:10:19] fit     jaguar a1=1.0 a2=0.4
```
- Status line emitted every `--status-interval` only when **dirty** (any live
  request, queue > 0, or state changed since last emission); fully idle → at
  most one trailing line.
- **The four audit lines (decision #40) exist at `--tune=measured` and nowhere
  else** — that is the tier freeze talking, not `--log-level`: the bus is not
  level-filtered, and these are the tuner's own actions (an idle rate probe and
  the answer it got, a belief crossing the trust gate, the migration veto with
  the ratio that fired it, a concurrency curve appearing or shifting). Cadence
  bounds them, not a verbosity dial. A probe that failed prints
  `probe <name> FAILED (<err>)`, because an audit that reports only its
  successes is a brochure — and since v0.5.2 `<err>` names the right noun: a
  build with no generation surface llmp can ask prints
  `probe <name> FAILED (no probeable route: /completion 404, /v1/completions
  404, /v1/chat/completions 404)`, because the ROUTE was missing rather than the
  backend, and the ladder that walked it is what knows all three refused
  (llamacpp §3). `migrate` truncates the session id like `bind` and
  prints the ratio to one decimal.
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
  changes only. `start` is the one record that carries a NESTED object
  (`tune:{via,keep?,price,runner?,ratio?,alt_hint?,alt_rr?,div_hint?,div_rr?}`,
  M7.1 decision #40), and only when the measured tier priced the admit: `keep`
  marks one the tier billed without contesting (the binding held), so it is the
  only key a contest never emits. An unstamped `start` — every lower tier, and
  any admit the tier did not price —
  has no `tune` key at all. `test_status::test_jsonl_schema` pins the key
  SEQUENCE of both `start` shapes (stamped and unstamped) and of every tuner
  record — including a probe's two shapes (answer vs failure) and the fit's
  fitted/unfitted pair — so a lower tier's stream is provably the pre-audit
  byte stream and the audit cannot silently rename a field it publishes.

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

- **Load windows and the ledger** (`status/aggregate.hpp`, §2.5; llmp-spec §5.3
  `tps_*`/`totals`/`fleet`). These are NOT another copy of the estimate above:
  `tps_now` measures STREAMS (a per-request 2 s estimator that is 0 for a stream's
  first seconds and dies with it), `Throughput` measures the ARRIVAL PROCESS, which
  is the only thing a fleet's "tokens/s" has ever meant.
  - `EvRequestProgress` feeds the DELTA (`tokens` is cumulative; storing the delta
    is what keeps Progress→Done from feeding a token twice) and `EvRequestDone`
    feeds whatever Progress had not reached — a one-shot response emits no Progress
    at all, so without that lump a whole response would be invisible to the meters.
  - `Totals` is fed ONLY by `EvRequestDone`, exactly one event per request (§7.3:
    Start is per attempt, Done once), which is what makes the ledger counts.
    `peak_active` is the exception: sampled at `EvRequestStart` from the live map
    (keyed by session, so a retry is one request) because a high-water mark that
    waited for a read would miss every burst that opened and closed between two
    snapshots. Per backend it counts that backend's live sessions; the fleet counts
    `live.size()`, which is what `in_flight` reports at the same instant.
  - The per-backend **`active`** comes from the same live map for every row the
    events alone create, for the same reason and since the same reasoning (#14).
    It used to be a mirror of Start/Done, which are events this module documents
    as UNPAIRED two lines above: a Start per attempt, a Done once, so the mirror
    kept the difference and a fleet showed busy slots on backends carrying no
    traffic. Where the app pulls the lease count (C18, `Router::snapshot`) the row
    already said this, and after v0.4.1 both sources agree by construction — the
    gauge counts the leases, the derivation counts the sessions those leases
    belong to. `test_a_retried_attempt_leaves_no_busy_slot` pins it.
  - The ledger's token figures are the upstream's own (`prompt_n`, `cache_n`) —
    summed into `tokens_in`, because they are siblings and not a part and a whole
    (§2.5) — so `requests_timed` is carried as their denominator: prompt counts exist only when
    the backend sent response timings, and "nothing reported" must not be printable
    as "zero tokens in" — hence `-1` for `cache_hit`/`head_avg_s`, the same
    unknown-sentinel `slots_detail.n_cache` uses. `head_avg_s` counts only
    `ttft > 0` for the same reason in the other direction: `ms_between` returns 0
    both for "no head was ever received" (`t_head` still epoch-zero) and for "the
    head arrived within the same millisecond", and the event cannot tell those
    apart, so the ledger says unknown rather than inventing a fast backend.
- Model handles out-of-order/late events gracefully (Done without Start →
  create+close ephemeral entry).
- `snapshot()` is the read path for **converged state** (console, JSONL, /stats,
  dashboard) — one shape, all consumers. The per-event ring is a separate read
  path (`events_since` / `events_newest`, both L4 reads): a reader that wants the
  last 3 s of facts must not have to pay for a whole gauge pull, and a gauge pull
  must not pretend its event list is the same thing as the delivery ring.
- **The ring is a delivery mechanism, not a history.** `seq` is per process and
  starts at 1, the cap is 1024 records, and a reader that arrives with a cursor
  the ring has already dropped gets a whole document (`snapshot`) rather than a
  diff it cannot verify. Consequences that a View must respect: a gap is normal
  (overflow), not an error; `events_newest()` is how a stream distinguishes
  "nothing happened since your cursor" from "your cursor is from a run that has
  since exited"; and nothing may treat the ring as an audit log — the JSONL
  stream on stderr is the durable record.
- **One field mapping for every envelope.** `render_event(seq, t, ev)` and the
  `events[]` entries inside `render_stats` come from the same `event_fields()`
  mapping, so `start`, `done`, `bind`, `queue`, `alert` … serialize identically in
  `/stats`, in `--log-json`, and as a pushed SSE frame. A rename or a new event
  type is one edit in one function, and a golden test covers all three
  consumptions at once.
- **The audit rides this doctrine, it does not extend it (decision #40).** The
  tuner's four records and `start.tune` are ordinary events on the same bus, so
  the JSONL stream IS the tuning audit record — no second log, no side channel,
  no new persistence format. And the status module PRODUCES none of them: core
  emits `migrate` at the migration-veto seam (L3), the app ticker emits
  `trust`/`fit` after draining the perf model's edges, the app's probe
  scheduler emits `probe`, and the proxy copies the Lease's stamp onto `start`.
  Everything the audit needs from this module is the mapping above, which is
  why making the measured tier explainable added no status API surface at all.
- No I/O in model; formatting only in views.

## 5. Acceptance Tests (BEFORE implementation)

`tests/status/` (fake clock; no network):
- `test_model_apply`: each event type mutates expected fields; Done-without-Start;
  ring wraparound; live-map cap; snapshot isolation (mutation after snapshot).
- `test_tps_estimator`: synthetic progress at constant 20 tps → estimate within
  ±10% after 3 simulated seconds; burst/pause decay; zero-progress → 0.
- `test_console_golden`: fixed snapshots → exact expected strings (§3), incl.
  DOWN duration rendering, idle suppression, dirty-only emission across ticks,
  `--no-request-log`, and the four audit lines (probe's adopted and `FAILED`
  shapes, `trust … up`, `migrate` with its ratio, a fitted curve) — v0.5.1
  golden.
- `test_jsonl_schema`: emitted lines parse with `llmp::json`, key set golden —
  now pinned for the stamped and unstamped `start` separately, and for the
  tuner records (decision #40).
- `test_view_thread`: start/tick/stop join clean; render interval honored ±
  slack; blocking view (test double that sleeps 2 s) does not block `emit()`
  ≤ 50 ms.
- `test_snapshot_vs_emit_deadlock`: 2 threads hammer `snapshot()` and `emit()`
  (all event types incl. gauge-provider that takes a foreign mock lock) for
  100k iterations under TSan; 10 s watchdog; also runs the `DEBUG_LOCK_ORDER`
  held-set assertion that L4 is never held across a gauge callback.
- `test_render_stats`: output matches llmp-spec §5.3 field-by-field (pinned
  field list is SHARED across llmp variants — same golden file in both builds;
  includes `oldest_lease_age_s` and `queued_oldest_age_s`, and the v0.3 load
  windows (`tps_smooth/15s/1m/5m/15m/peak` per backend, `fleet` at the root), the
  per-backend and fleet `totals` ledger and `meta.cost`. The load windows are
  the ONLY normalised value in the golden: `emit()` stamps arrivals with
  `util::now()` (the frozen event signature carries no time), so the golden's events
  land as far apart as the runner's scheduler lets them and each window reads
  Σtokens·e^-ε/tau/tau for an ε nobody owns — pinning that byte-exact would pin
  thread scheduling. What the windows MEAN is pinned to the last digit instead,
  at instants a test writes down, in `test_status_load.cpp` (`Throughput` owns
  no clock, which is what makes that possible) — and both ends of such an
  identity must come from ONE clock reading, because an exponential kernel
  charges a wrong gap at gap/tau: a 1e-6 tolerance there is a 15 µs budget on
  the 15 s window, which a loaded runner pays without noticing. Claims about
  what the meter was FED, where the two instants are the EVENTS and no read can
  align them, belong on `peak` (divided by the bucket's own width) rather than
  on a window. The two EMPTY-document goldens stay byte-exact with no
  normalisation: with no events there is no arrival instant for a clock to
  vary. Byte-exact against a
  whole-document golden, so the **v0.3 envelope is pinned too**: `schema`, `t` and
  `wall_t` rendered from the injected time (never a clock read), `meta` from the
  caller's `StatsMeta`, `live`, `events[]` with their delivery `seq`, and an empty
  `capabilities` — plus the **KV detail trio**: `slots_state` rendered on EVERY
  backend (including one that is merely `off`, because "polling is disabled" is
  information, not an absence), `slots_age_s` at `-1` when no read is datable,
  and `slots_detail` present only when rows exist and carrying the `-1`
  "backend did not say" `n_cache` sentinel as a number, plus `prefill_only`
  emitted only when `true` (a state word read off the prefill-phase
  `is_processing` vocabulary — modules/llamacpp.md §2); and the **identity
  trio (v0.4)**: `props_state` on EVERY backend from the fixed ladder
  `pending|unsupported|unavailable|ok` (`slots_state`'s ladder minus `off` —
  there is no props flag to be off), `props_age_s` at `-1` when no read is
  datable, and `props` present only when the read produced at least one fact,
  numbers carrying the same `-1` "did not say" sentinel; and the **scoreboard
  trio (v0.4)**: `metrics_state` on EVERY backend from the full ladder
  `off|pending|unsupported|unavailable|ok` (`slots_state`'s ladder IN FULL — this
  read has a flag, so a default build's honest answer is a word and not a
  missing field), `metrics_age_s` at `-1` when no read is datable (a real poll
  age otherwise, which is what tells "read 26 s ago" from a stalled poller once
  `meta.ui_backend_metrics_interval_s` is beside it), and `metrics` present only
  when a read produced at least one fact — with `reused` in the BACKEND's own
  word (its KV reuse, never llmp's `cache_hit`) and the `-1` sentinel intact on
  every number, because an idle backend answers some of these as `null` and a
  rendered `0` would be a measurement it never made. Plus the `?view=core`
  document, whose golden asserts the volatile sections are present and the ones
  that do not move are ABSENT. `render_event`'s entry is golden-compared against
  the same record inside `events[]`, which is what keeps the two envelopes from
  drifting.

## 6. Agent Brief

You own `src/status/` and `tests/status/`. The event set is a **contract** —
additive changes OK with a note; renames/semantics changes need approval from the
core/proxy owners. Keep the model allocation-bounded (no unbounded growth under
any event storm — fuzz: 100k random events, assert memory bound + no deadlock).
The console view is the user's only window into llmp: make the status line
scannable at a glance; get format sign-off in review.

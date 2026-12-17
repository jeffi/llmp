# llmp Master Specification

Status: draft for review. Version 0.1 (2026-10-31).

## 1. Purpose

llmp is a single-binary LLM proxy that sits between agents (OpenCode and similar
OpenAI-API clients) and a set of heterogeneous llama.cpp servers, exposing one
OpenAI-compatible endpoint. Its core value over general-purpose gateways (LiteLLM):

- **Cache-affinity routing.** Keeps a conversation pinned to the backend that holds
  its KV cache, exploiting llama.cpp prompt caching (`cache_prompt`, LCP slot
  matching, `--cache-ram`, `--cache-idle-slots`).
- **Capacity-aware admission.** Never sends more concurrent requests to a backend
  than its `llama-server -np N` slot count; queues politely instead.
- **Performance-weighted placement.** Static per-backend speed weights with a
  concurrency-degradation model, so a fast server shared by 2 requests yields to an
  idle slower one when rates are comparable.
- **Zero dependencies, minimal footprint.** Static-linkable C++20, no TLS, no
  Python, no runtime services. Network security (if any) is out of scope — ssh
  tunnels are the assumed transport.

**Target scale (normative).** Initially 1 operator; target ~20 users and up to
~10 backends, worst-case concurrent streams in the low hundreds. v1 is
explicitly **not** optimized for 1000s of concurrent connections —
thread-per-connection plus a single core lock is the right shape at this
scale; larger external deployments (1000s of connections) are tracked as the
v2 driver (the sanctioned poll/reactor migration), not a v1 requirement.

## 2. Non-Goals (v1)

- TLS / HTTPS anywhere (assumes ssh tunnels or trusted LAN; plaintext HTTP).
- Anthropic `/v1/messages`, embeddings, rerank, `/v1/responses` (design must not
  preclude adding them).
- Multi-model routing / model load-unload coordination (design keeps a `model`
  string on every request/backend so it can be added later — see §12).
- Automatic ssh tunnel management (future: subprocess management of `ssh -L`).
- Robust reconnect with server-side response buffering (future — see §12).
- OS status-bar integration, Prometheus metrics. (A monitoring **page** is not a
  non-goal since v0.3: llmp serves `/ui` itself from embedded assets — see §8.
  It is deliberately a *reader*, not a management console: nothing is mutated,
  and there is no remote code, no bundler and no third-party script in it.)
- Authentication beyond one static key per lane: the API key (`$LLMP_API_KEY`,
  or the deprecated `--api-key`; or none) for `/v1/*`, plus one read-only
  dashboard token (`$LLMP_UI_TOKEN` / `--ui-token`, auto-minted when a key
  exists) for `/stats` and `/stats/stream`. No users, no sessions, no rotation,
  no per-key scoping beyond these two lanes.
- CORS (llmp serves API clients, not cross-origin browsers; no CORS headers
  emitted). The dashboard works without them because it is served by the same
  origin as the data it reads — the only browser it is designed for.
- LAN/WAN exposure: default bind is 127.0.0.1 and remote use is **SSH-tunnel
  only** (`ssh -L 8108:localhost:8108`), which also supplies transport
  security — hence no TLS. The API key (`$LLMP_API_KEY`) is a convenience gate,
  not a security
  boundary.
- Log rotation with `--log-file` (append-only; external tooling assumed).
- HTTP/2. HTTP/1.1 only.

## 3. Supported Behavior Summary

| Area | v1 behavior |
|---|---|
| Endpoints (client-facing) | `POST /v1/chat/completions`, `POST /v1/completions`, `GET /v1/models`, `GET /health`, `GET /stats` |
| Streaming | SSE byte-for-byte relay, flush per chunk; client disconnect aborts upstream |
| Identity | prefix-affinity digest lookup → new session; no client-declared identity (§6.4) |
| Full capacity | FIFO queue; `--queue-timeout SEC\|inf`; HTTP 429 on timeout |
| Backend failure | Retry on a different backend if zero response bytes sent; else stream error |
| Health | Failure-driven + polling. Unhealthy backends excluded from routing **immediately**; offline backends re-probed every `--offline-probe-interval` (60 s); their affinity bindings are evicted (cache is gone) |
| Console status | Event lines (backend up/down, request done, queue timeouts) + periodic status line (`--status-interval` 10 s): per-backend health, active/slots, per-connection t/s, queue depth, binding count |
| Status architecture | All observability flows through the `status` module event bus (MVC): Model = `StatusModel`, Views = console, `--log-json` JSONL stream, `/stats` renderer; a future interactive dashboard is just another View |
| Model field | Passed through unmodified; recorded per request/backend (multi-model future) |
| Auth | Optional API key from `$LLMP_API_KEY` (or deprecated repeatable `--api-key`), `Authorization: Bearer` check on all except `/health` |

## 4. Architecture

### 4.1 Layering

```
            client (agent)
                 │  HTTP/1.1 (plaintext, keep-alive)
        ┌────────▼─────────┐
        │      http        │  transport: Server (thread-per-conn), Client (pool)
        ├──────────────────┤
        │     proxy        │  pipeline: routes, auth, digest, relay, retry   ← thin
        ├────────┬─────────┤
        │  core  │ llamacpp│  core: decisions (pure) — llamacpp: backend smarts
        ├────────┴─────────┤
        │ status json util │  infrastructure (status = event bus, §5.4)
        └──────────────────┘
```

Rules:
- `core` contains **all routing/state logic and zero I/O** — no sockets, no threads
  started, no clocks read directly (time is passed in). This makes it deterministically
  unit-testable and it is the heart of the product.
- `proxy` is orchestration only; business rules live in `core`.
- No module includes from a higher layer; `app` is the only place that wires things.

### 4.2 Processes and threads

Single process. Threads:

| Thread | Count | Role |
|---|---|---|
| accept loop | 1 | `http::Server::serve` |
| connection workers | 1 per client conn, cap `--max-clients` | run the proxy pipeline; block in queue if needed |
| health poller | 1 | polls backend `/health` + `/v1/models` refresh — serially, each probe on a dedicated connection fully bounded by `--probe-timeout` (one wedged backend cannot starve the others' cadence; llamacpp §2) |
| maintenance ticker | 1 | TTL/LRU eviction, idle-connection reaping, runs on `--tick-interval` |
| status views | 1 | consumes `StatusModel` events on its own thread; renders console status lines + JSONL (future dashboard slots in here; blocking stderr never stalls workers) |

Shared mutable state (backend registry, affinity index, wait queues —
ticket records; §7.2) is guarded by the **single core lock L3** (§4.4). The
kernel itself never blocks; the only waits are inside the blocking `acquire()`
wrapper, each on its own ticket-local condvar (§4.4). At target scale
(~20 users, streams in the low hundreds) contention is irrelevant; one lock
eliminates an entire class of ordering bugs. The proxy hot path holds L3 only
for routing decisions and index updates — never across socket I/O, and never
while an `AdmitFn` runs.

### 4.3 Request lifecycle

```
1  read request (http::Server worker)
2  path route; auth check
3  parse JSON body → PromptDigest (canonical text + checkpoint hash chain)
4  resolve SessionKey: digest lookup (deepest hit) → new id if none
5  Router::acquire(request, queueTimeout, cancel) → Lease  [blocking wrapper over
   the ticket kernel; parks on a ticket-local condvar in the FIFO queue if full]
6  AffinityIndex::index(session, digest, backend)      [bind/rebind at admit time]
7  http::Client::post_stream(backend, raw body bytes)  [keep-alive pooled]
8  relay response: SSE events flushed as received; count events, time first byte
9  on finish: Lease release → notify queue waiters; refresh binding last_seen;
   emit EvRequestDone (feeds StatusModel → console line, /stats ring, JSONL)
   (on connect-failure before response head: release, blacklist that backend for
    this attempt, go back to 5 excluding it — up to --retries)
```

Invariant: raw request/response bytes are relayed **unmodified**. JSON is parsed for
*inspection only* (session key, model name, stats). This avoids reserialization
fidelity bugs and keeps llmp transparent.

### 4.4 Concurrency contract (normative)

Every thread, lock, and wake path is enumerated here. **A patch that adds a
thread or a lock must amend this section first** (review checklist item).

#### Thread inventory & shutdown join order

| # | Thread | Owned/started by | Shutdown join |
|---|---|---|---|
| T1 | main → accept loop | `app` | 1st: `Server::stop()` then join |
| T2× | connection workers | `http::Server` bounded pool | 2nd: drain window ≤ 30 s, then cancel-flag + unblock |
| T3 | maintenance ticker | `app` | 3rd |
| T4 | health poller | `app` (co-located with ticker acceptable; then T3/T4 join as one) | 4th |
| T5 | status views | `status::ViewThread` | 5th — last, so it can log the shutdown itself |

All threads owned and joinable; `detach()` prohibited. Shutdown sequence:
set `stop_requested` → wake (pipe + notify) → ordered joins → exit code.

#### Lock inventory

| # | Lock | Protects | Nesting |
|---|---|---|---|
| L1 | `http::Server::conns_mtx_` | conn count/registry, listen fd state | **leaf** |
| L2 | `http::Client::pool_mtx_` (per backend) | free/busy conn lists | **leaf** — socket fd ops (read/write/close) happen only while the fd is *checked out* by the calling thread, never under L2 |
| L3 | `core::Router::mtx_` ("core lock") | BackendRegistry mutable state, **AffinityIndex (bindings, checkpoint map, tickets — the index shares L3; core has exactly ONE mutex)**, wait queues (ticket records), health state machine | may acquire **L4** (event emit) and **L6** (EvictSink push). Never L1/L2/L7/L8, never socket I/O, never blocking log writes, **never an `AdmitFn` callback** (fired after the pass completes and L3 is released — §7.2/core §2) |
| L8 | `TicketWait::mtx` (one per blocked `acquire()`, caller-owned) | the blocked wrapper's resolved-outcome slot + its condvar | **leaf** — taken only by the wrapper (wait loop) and by the ticket's resolution firing *after L3 is released*; never held across any Router/http/logging call; created/destroyed by the waiting thread only |
| L4 | `status::StatusModel::mtx_` | model state; notify of view condvar | **leaf** |
| L5 | `util` logger internal | stderr/file serialization | **leaf** |
| L6 | app EvictSink queue `mtx_` | bounded notice deque (cap 256) | push-side callable from under L3; overflow alert **L6 → L4**; otherwise leaf |
| L7 | `llamacpp::ModelRegistry` `mtx_` | model id lists + rendered doc | **leaf** — written by poller (C15), read by one request worker (C16), never holding any other lock |
| L9 | `perf::PerfModel::mtx_` | per-backend EWMA stats + bins (modules/perf.md) | **leaf** — ingest from workers via the status fan-out (C22, L3-free like L4), snapshot from `/stats` workers, hot-bin reads from `score()` under L3 (M6c §7.1 — short read, never re-enters core); never calls out while held |
| L10 | `llamacpp::SlotsCache::mtx_` (v0.3, `--ui-slots`) | the KV panel map: per-backend `{state, rows, note, instant}` (modules/llamacpp.md §3) | **leaf** — ONE writer (the health poller, T4, after its socket read completes; no read is in flight while held), many readers (the `/stats` gauge pull on T2, C18). Copy-in/copy-out with nothing called under it, so a wedged backend can age the panel but never make a reader wait behind I/O |
| L11 | `llamacpp::PropsCache::mtx_` (v0.4) | the backend identity map: per-backend `{state, at, note, props}` (§5.3 `props`) | **leaf** — same shape as L10 by design: ONE writer (the health poller, T4, after its `/props` read completes), many readers (the `/stats` gauge pull on T2, C18). Copy-in/copy-out with nothing called under it; the fetch itself happens at most once per backend per healthy epoch, so the lock's write rate is a restart counter, not a poll rate |
| L12 | `llamacpp::MetricsCache::mtx_` (v0.4, `--ui-backend-metrics`) | the scoreboard map: per-backend `{state, at, note, metrics}` (§5.3 `metrics`) | **leaf** — the L10 shape again, including its rate: ONE writer (the health poller, T4, after its `/metrics` read completes; no read is in flight while held), many readers (the `/stats` gauge pull on T2, C18). Polling at the slow tier makes the write rate one in ten seconds per backend, and a tri-state `Off` state means a default build never takes the lock at all |

**Acquisition order (acyclic ⇒ deadlock-free by construction):** leaves
(L1, L2, L4, L5, L7, L8, L9, L10, L11, L12) are never held while acquiring anything else; legal
nesting is **L3 → {L4, L6}** and **L6 → L4**. L8 never nests with anything
(including L3): the kernel's resolution path releases L3 *first*, then takes
the ticket's L8 to store the outcome and notify. Consequences, pinned by
tests:

- Core emits events synchronously while holding L3 (bind/evict/backend-down) —
  allowed, matches the order.
- `StatusModel::snapshot()` must call its pull-gauges callbacks (L1, L3)
  **before** acquiring L4 and merge results after. Holding L4 across a gauge
  pull inverts the order → AB-BA deadlock against emit; regression test
  `test_snapshot_vs_emit_deadlock` (status module) hammers snapshot() and emit()
  from two threads under TSan with L4-hold assertions.
- Code must not call `http::Client`/`Server` methods, `util::log`, or any view
  code while holding L3 — emit to L4 is the *only* re-entrant call from core.
- **`AdmitFn` never runs under L3** (kernel law, shared with the poll variant):
  during an admission pass (lease release / health change / ticket expire or
  cancel) the kernel collects admissions/cancellations into a local list and
  fires the callbacks only after the pass completes and L3 is released. A
  callback may re-enter `Router` (fresh, higher ticket number — fairness
  preserved). A `cancel_ticket` racing within the pass resolves the ticket
  exactly once: first resolver wins, later resolution is a no-op. Pinned by
  `test_ticket_kernel_pass` (core; `DEBUG_LOCK_ORDER` additionally
  asserts L3 is not held at callback entry).

#### Wait/wake protocol (ticket kernel + blocking wrapper)

- The kernel (`try_acquire`/`release`/`on_health`/`cancel_ticket`/
  `expire_ticket`) **never blocks and never waits** — it mutates ticket state
  under L3 and resolves tickets (§7.2). All waiting lives in the threaded
  build's blocking `acquire()` convenience wrapper: after `try_acquire`
  returns a `TicketId`, it waits on that ticket's **ticket-local condvar**
  (L8) in `wait_for` slices of **≤ 250 ms**, evaluating the `CancelFn`
  (stop ∨ hangup probe) each slice — bounded slices let waiters re-check the
  stop flag without inventing a signal→condvar injection path; `CancelFn`
  true → `cancel_ticket(id, Shutdown)` resolves the ticket. A passed ticket
  deadline is resolved via `expire_ticket` from the same loop. (Worst-case
  shutdown latency contribution: 250 ms; acceptable.)
- Resolution firing (wake sources: `Lease` release, `on_health` transitions,
  ticket join/leave, `cancel_ticket`/`expire_ticket`): the kernel runs one
  admission pass under L3, collecting resolutions, then — **after releasing
  L3** — invokes each ticket's `AdmitFn` exactly once and wakes any wrapper
  parked on that ticket (store outcome under L8, `notify_one`). No notify is
  ever issued under L3; no lost wakeups (the outcome slot is set before
  notify, and the wrapper re-reads it every slice).
- The ticket counter and FIFO order live under L3; head-of-queue (no barging)
  is checked inside the kernel's admission predicate, so every pass
  re-evaluates fairness.
- `Lease::~Lease()` is `noexcept`: takes L3, `active--`, runs the admission
  pass, fires collected resolutions after L3 release; safe to run on any
  thread including exception unwinding; moved-from Lease is inert.

#### Atomics (whitelist — no others permitted)

- `util::stop_requested` — `std::atomic<bool>`, written from the async-signal
  handler (store + single `write()` to a self-pipe; accept loop and tickers use
  the pipe/poll-timeout to wake). Read by workers at defined checkpoints.
- Per-request `cancel_flag` — `std::atomic<bool>`, owned by the request worker;
  in practice same-thread (client-gone is detected inside the worker's own
  chunk callback) but atomic because it crosses the `http::Client` API
  boundary.
- `ui::StreamSlots::live_` — `std::atomic<int>` (v0.3, `--ui-max-streams`):
  CAS-incremented on accept, released by the stream's own RAII guard. A counter
  with no companion state, so a lost race means one reader gets 503 +
  `Retry-After` and retries — the answer an over-cap admission must give anyway.
- `app`'s `server_gauge` — `std::atomic<const http::Server*>` (v0.3,
  `clients_active`): set once the Server exists, nulled when its accept loop is
  gone. Needed because the gauge pull is registered before the Server is
  constructed, and it reads "nothing is listening" instead of touching a dying
  object (modules/app-integration.md §1.2).
- `Adapter::slots_unsupported_` — `std::atomic<bool>`, relaxed (v0.3,
  `--ui-slots`): the 501 latch, written by both the erase path (T3) and the KV
  poll (T4). One bit, one legal transition, and nothing else is published with
  it — which is the distinction the rule below draws.
- `Adapter::props_unsupported_` — `std::atomic<bool>`, relaxed (v0.4): the
  `/props` 404/501 latch. One writer today (the health poller, T4), made
  atomic for the same reason the slot latch was — a second owner only has to
  appear for the bit to be a race, and a missed sighting costs at most one
  fetch per process life.
- `Adapter::metrics_unsupported_` — `std::atomic<bool>`, relaxed (v0.4,
  `--ui-backend-metrics`): the `/metrics` latch, set on `404`/`501` AND on a
  `200` whose body is Prometheus text (a stock `llama-server --metrics` — the
  same "fact about the build" in a different costume). Same reasoning as the
  two above, with a sharper edge: an unlatched retry is a fresh stdlib
  connection and ~15 KB per backend per interval, forever, against a server
  that will never answer differently.

  These five are the permitted shape: a single-word fact whose stale value is
  itself a legitimate answer. No other cross-thread atomics, no double-checked
  locking, no relaxed flags guarding structured data — anything else shared goes
  behind L1–L12.

#### Data-race hygiene

- Never read core state (Backend fields, bindings, queue depths) outside L3 —
  including for logging; use `Router::snapshot()`/`StatusModel`.
- Socket fd ownership: exactly one thread at a time (checkout/release under L2);
  mid-stream failure ⇒ fd closed by owner, never returned to pool.
- `StatusModel` applies events synchronously under L4; state is a converging
  snapshot store, not an ordered event log — no cross-source ordering guarantee
  is relied upon anywhere.
- `StatusSink::emit()` from a worker must never block on view rendering:
  rendering happens only on T5; L4 holds are copy-in/copy-out short.

#### Verification

- **TSan** has its own CMake preset (incompatible with ASan — separate build;
  see 00-infra). `scripts/ci.sh --tsan` builds it and runs `ctest -L
  concurrency`: the label is what decides coverage (filename pattern
  `concurren|thread|race|stress|signal`, with one hand-labelled exception), so a
  new threaded test joins the phase by being named honestly rather than by
  editing a list here. As of v0.3 that is 7 tests, including
  `llamacpp::test_llamacpp_kv_concurrent` (the KV cache under a concurrent reader,
  and the 501 latch under its two writer threads).
- **A sanitizer report fails the test.** Apple's UBSan and TSan runtimes both
  default to `halt_on_error=0`: the banner prints, the test exits 0, and ctest
  hides a passing test's output. So both `UBSAN_OPTIONS` and `TSAN_OPTIONS` are
  set to `halt_on_error=1:print_stacktrace=1` in the test ENVIRONMENT
  (CMakeLists.txt §"Hardened sanitizer gates"). TSan needed it for the reason
  worth remembering: a race that changes no assertion's value on the machine
  being tested — reading a `bool` that happens to already hold the right bit —
  made the TSan phase green by construction. Verified by reintroducing one: the
  same build that reported PASS under the old default fails `ctest` under this.
- ASan/UBSan preset runs the same suites for memory/UB.
- `test_threading_smoke` additionally asserts lock-order instrumentation in a
  debug build: a `DEBUG_LOCK_ORDER` variant of L3/L4 acquire records
  held-sets and aborts on order violation (cheap, test-only).

## 5. Data Model (cross-module contracts)

All shared types live in `core` unless noted. Naming: `snake_case` members,
`PascalCase` types, `llmp::<module>` namespaces. All timestamps are
`std::chrono::steady_clock::time_point` (`util::TimePoint`); wall-clock only in
logs/stats output.

### 5.1 Configuration (plain data; §10 CLI maps 1:1)

```cpp
// util — the ONLY configuration representation in the system.
struct BackendOpt {
  std::string name;              // "jaguar"
  std::string host;              // parsed from URL (v1: http only)
  uint16_t    port;
  int         slots = 1;         // mirrors llama-server -np
  double      speed = 1.0;       // relative tok/s weight
  std::string model;             // optional; informational in v1
};

struct Options {                 // default-constructible; every field defaulted
  std::string listen_host = "127.0.0.1";
  uint16_t    listen_port = 8108;
  std::vector<BackendOpt> backends;
  Duration queue_timeout   = 120s;      // Duration supports INDEFINITE sentinel
  BoundFullPolicy bound_full_policy = BoundFullPolicy::Wait;  // Wait|Spill|Reject
  Duration cache_reserve   = 600s;      // keep freed backend reserved for last session
  Duration session_ttl     = 1800s;     // binding lifetime without a hit
  size_t   max_bindings    = 1024;      // LRU cap on affinity bindings
  size_t   prefix_block    = 1024;      // bytes per affinity checkpoint block
  double   warm_penalty    = 0.25;      // multiplier for warm-for-other-session backend
  bool     warm_penalty_enabled = true;
  int      retries         = 2;         // attempts total on connect-failure-before-head
  Duration health_interval = 15s;       // healthy-backends probe; 0 disables all
  Duration offline_probe_interval = 60s; // unhealthy-backends re-probe cadence
  Duration probe_timeout = 5s;          // bounds the ENTIRE probe transaction
                                        // (connect + head + body) per probe per
                                        // backend, on a dedicated non-pooled
                                        // connection (llamacpp §2, §8)
  Duration idle_conn_reap  = 120s;
  Duration tick_interval   = 1s;
  bool     erase_on_evict  = false;
  size_t   max_body_bytes  = 64ull << 20;
  int      max_clients     = 128;
  std::vector<std::string> api_keys;    // empty = no auth; from $LLMP_API_KEY and/or --api-key (deprecated)
  LogLevel log_level = LogLevel::Info;
  std::string log_file;                 // empty = stderr
  bool     log_json = false;
  Duration status_interval = 10s;       // console status line; 0 disables
  bool     request_log = true;          // --no-request-log suppresses done lines
  bool     send_backend_header = true;  // --no-backend-header opt-out (§8)
  Duration client_idle_timeout = 3600s; // server-side keep-alive idle (§8)
  Duration connect_timeout     = 5s;    // client-side (§8)
  // Self-tuning state (M6b, §5.6): empty state_file disables all persistence.
  std::string state_file;               // --state-file; unset = OFF
  Duration state_save_interval = 60s;   // 0 = save on shutdown drain only
  Duration stat_ttl = 7d;               // loaded samples older than this ignored
  // M6f (decision #38): ALSO persist affinity bindings (same doc, additive
  // root `bindings` key). validate(): requires state_file.
  bool persist_bindings = false;
  // Self-tuning tiers (M6c, §7.1, decision #35): Off unwires the perf
  // pipeline completely. validate(): state_file requires a non-off tier;
  // persist_bindings requires state_file; tune_min_samples >= 1.
  TuneLevel tune = TuneLevel::Off;      // Off | Observe | Speed | Load | Cache
  uint64_t  tune_min_samples = 20;      // PerfModel hot gate
  Duration  tune_half_life = 600s;      // PerfModel slow-EWMA half-life
};
```

All `Duration` values accept **fractional seconds** on the CLI (`0.2`, `1.5s`,
`5m`, `120`, `inf`) — required for accelerated integration tests (§7.1 trace).

The CLI parser (`util`) is the only v1 writer of `Options`; a future `--config`
JSON loader writes the same struct. Precedence rule (documented for the future):
CLI > file > default. No module ever reads argv or a file directly.

### 5.2 Core domain types (core)

**Authoritativeness rule:** the frozen public headers in the module specs
(`modules/core.md`, `modules/status.md`, `modules/http.md`, …) are the contract;
this section is a readable sketch. Where they differ, the module header wins and
this section must be corrected in the same review (a `DEBUG`-level review
checklist item, not a silent divergence).

```cpp
using BackendId = uint32_t;

// Mutable runtime state; every field guarded by the single core lock L3
// (§4.4). AffinityIndex state shares this same lock — there is exactly one
// mutex in core.
struct Backend {
  BackendId     id;
  BackendOpt    cfg;                    // immutable copy of static config
  int           active = 0;             // leases held (0..cfg.slots)
  HealthState   health = HealthState::Unknown;   // §7.4
  TimePoint     last_ok, last_used, down_since;
  std::string   last_error;
  // affinity-relevant:
  std::optional<std::string> warm_holder; // session_id whose cache we believe is here
  TimePoint     warm_since;               // refreshed at LEASE RELEASE (§7.1)
};

struct PromptDigest {          // PRODUCED BY CORE via make_digest(); proxy and
                               // status consume it read-only (§5.5 ownership)
  std::string canonical;       // canonical cache-affecting text (§6.1)
  util::Hash2 full;            // 128-bit (§6.2)
  std::vector<util::Hash2> chain;  // chain[i] = H2(canonical[0..(i+1)*block])
  size_t  depth() const;       // chain.size()
};

// Header home: <llmp/core/session.hpp> (standalone-compilable, §00-infra)
struct SessionKey {
  std::string id;                       // always "p<full.a hex>" — derived,
  // no client-declared identity of any kind (§6.4)
};

struct Binding {                          // owned by AffinityIndex
  std::string session_id;
  BackendId   backend;
  util::Hash2 digest_full;                // most recent full hash bound here
  std::vector<util::Hash2> chain;         // checkpoints known for this session
  TimePoint   last_seen;                  // refreshed on hit AND on finish
  int         refs = 0;                   // in-flight leases
};

struct RouteRequest {
  SessionKey           session;
  const PromptDigest*  digest;            // never null for chat/completions
  std::string_view     model;             // passthrough + future routing key
  TimePoint            now;               // injected clock
  std::vector<BackendId> exclude;         // attempted backends (retry §7.3)
};

enum class Reject { QueueTimeout, NoHealthyBackend, Shutdown, BoundFull };
// BoundFull: --bound-full-policy reject with the bound backend full — an
// at-enqueue rejection (§7.2); maps to 429 like QueueTimeout.
// (client-cap rejection lives in http::Server as an immediate 503; it is NOT a
//  Router outcome.)

// Abort probe, evaluated by the blocking wrapper every wait slice (§4.4,
// §7.2). Proxy composes stop_requested ∨ Sink::probe_hangup(); core itself
// performs no I/O. Threaded build only (the poll variant cancels tickets
// from events instead).
using CancelFn = std::function<bool()>;

// RAII capacity reservation. Destroying releases one slot on `backend` and
// runs the kernel's admission pass. Move-only; noexcept dtor.
class Lease {
 public:
  BackendId backend() const;
  ~Lease();
  // ...
};

using TicketId = uint64_t;   // == the §7.2 ticket number
// Completion fires EXACTLY ONCE per ticket with the final outcome; invoked
// on the thread that caused the transition, AFTER the core lock (L3) is
// released — AdmitFn must never run under L3 (it may re-enter Router).
using AdmitFn = std::function<void(std::variant<Lease, Reject>)>;

class Router {   // ticket-first admission kernel; owns wait queues; sole
                 // mutator of Backend::active; kernel operations never block
 public:
  // Never blocks. Immediate Lease if admitted now; TicketId if queued (`done`
  // fires later — the only outcome channel for queued tickets, and
  // QueueTimeout is ALWAYS a ticket outcome); immediate Reject ONLY for
  // no-candidates-at-enqueue cases (NoHealthyBackend/Shutdown, plus
  // BoundFull for policy Reject per §7.2; `done` is not
  // called). `timeout` is recorded on the ticket; nothing fires it by itself
  // — see expire_ticket.
  std::variant<Lease, TicketId, Reject> try_acquire(const RouteRequest&,
                                                    Duration timeout,
                                                    AdmitFn done);
  // Timeout seam: resolves the ticket's done with Reject::QueueTimeout (+
  // EvQueueTimeout + EvQueue leave); no-op if already resolved. The threaded
  // acquire() wrapper calls it from its slice loop when the deadline passes;
  // shared tests drive it directly; the poll build wires it to a timer.
  void expire_ticket(TicketId);
  // Idempotent; resolves done(why) + EvQueue(depth-1); first resolver wins,
  // later resolution attempts are no-ops (§4.4 pass rule; core.md §2).
  // Called from the CancelFn path
  // (hangup/stop) and shutdown.
  void cancel_ticket(TicketId, Reject why);
  // Blocking convenience (THREADED BUILD ONLY, separate TU — the poll build
  // compiles the kernel without it): try_acquire; if Ticket, waits on a
  // ticket-local condvar in ≤ 250 ms slices evaluating `cancel`; returns the
  // same variant the AdmitFn would have received. cancel_ticket() from the
  // CancelFn path resolves it (§4.4).
  std::variant<Lease, Reject> acquire(const RouteRequest&, Duration timeout,
                                      const CancelFn& cancel);
  void release(BackendId, TimePoint now);   // Lease dtor calls this
  void on_health(BackendId, bool ok, std::string err, TimePoint now);
  // TTL/LRU sweeping lives on AffinityIndex (void; notices via EvictSink, §5.5
  // C10) — Router exposes no sweep.
};

enum class EvictReason { Ttl, Lru, BackendDown };
struct EvictNotice { std::string session_id; BackendId backend; EvictReason reason; };
```

### 5.3 Stats & observability model (data in `status::StatusModel`, §5.4; rendered by `status::render_stats`)

```cpp
struct RequestRecord {  // kept in a fixed-size ring per backend (default 256)
  TimePoint t_start, t_head, t_first_token, t_end;
  std::string session_id;    // truncated
  uint64_t req_bytes, resp_bytes;
  uint64_t sse_events;       // approximates streamed tokens
  int      status;
  bool     client_aborted, upstream_failed;
  BackendId backend;
  // Derived (computed at /stats time, not stored): est_tok_per_s =
  //   sse_events / (t_end - t_first_token)  → feeds future measured-routing policy
};
```

`GET /stats` renders JSON — **pinned field list** (`test_render_stats` asserts
exactly this; the pinned list is shared across llmp variants — identical
golden in the threaded and future poll builds): per-backend
`{name, url, slots, active, queued, healthy, warm_holder, last_error,
down_since, tps_now, tok_per_s_ewma, erase_count, oldest_lease_age_s}`
(`active` = requests the backend is RUNNING at the instant the document was
built — a count of live state (the core leases where the app pulls that gauge via
C18, the `live` sessions bound to the backend where it does not), never a total
accrued from events: §7.3 emits `EvRequestStart` per attempt and `EvRequestDone`
once, so an accrued Start/Done figure kept a busy slot for every retried request
(#14, fixed v0.4.1). It follows that `sum(active)` and `requests_in_flight` are
the same number by definition, not by luck; `tps_now` = sum of live-request estimates; `tok_per_s_ewma` = EWMA over
completed `RequestRecord`s; feeds future measured routing;
`oldest_lease_age_s` = age in seconds of the longest-held active lease on
that backend, 0 when `active == 0` — wedged-request visibility, pure gauge,
no EvAlert) + totals `{bindings, queue_depth, requests_in_flight,
clients_active, queued_oldest_age_s}` (`queued_oldest_age_s` = age in
seconds of the head-of-queue waiter, 0 when `queue_depth == 0`) + `recent`
RequestRecord list (bounded) + `bindings_view` (capped, status.md §2). This
doubles as the debugging surface and the data feed for the dashboard (§8) and
future measured routing.

**v0.3 additions (all additive — a v0.2 reader sees the same values it always
did, in the same positions):**

| field | meaning |
|---|---|
| `schema` | integer document version, **1**. Bumped only on a breaking change; additive fields never bump it, so a reader keys on it to detect *incompatibility*, not evolution. |
| `t` | llmp's own clock (`steady_clock` seconds since process start) at the instant the document was built. Every other timestamp in the document — `recent[].t_end`, `live[].t_start`, `events[].t`, `bindings_view[].last_seen` — is in this same unit, so ages are `t − ts` and never need a clock comparison. |
| `wall_t` | Unix epoch seconds for the same instant as `t`. The two exist as a pair so a reader that is not the local clock (a browser) can join the monotonic timeline to wall time and keep aging rows between documents. |
| `meta` | `{version, build, listen, tune, uptime_s, ui, ui_slots, ui_interval_s, ui_slots_interval_s, ui_backend_metrics, ui_backend_metrics_interval_s}` — what is running, and how fast the volatile parts would refresh. The cadences ship because they are separate knobs: `ui_interval_s` is the stream's tick, `ui_slots_interval_s` the KV poll's, `ui_backend_metrics_interval_s` the scoreboard poll's — and "read 9 s ago" is normal or stale only relative to the one it should have arrived on. `ui_backend_metrics` says the tier was never asked for: a page that silently omitted the "backend" scoreboard line would read like the backends have nothing to say. |
| `live` | the requests in flight right now: `{session, backend, kind, stream, t_start, t_last, tokens, est_tps, req_bytes}` (`t_last` = most recent progress event, so a stalled stream shows as age-without-tokens; same shape as the console's live column, `status::StatusModel::Snapshot::live`). |
| `events` | the catch-up ring (§5.4 `IndexedEvent`): `{seq, t, ev, …}` newest last. Present only when the reader asks (`?since=<seq>`), or on the stream's snapshot frame. `seq` is a monotonic delivery number, per process — a reader that sees a gap must re-baseline from a fresh document instead of trusting a diff. |
| `capabilities` | the list of *mutations* this build accepts. **Empty in v0.3**, and the whole point of publishing it: a future admin UI reads the list instead of guessing, and the read-only lane has nothing to be cautious about because there is nothing to do. |
| `backends[].slots_state` | why the per-slot KV panel is empty when it is empty: `ok` \| `pending` \| `unavailable` \| `unsupported` \| `off`. **Always a string, in every build** — including one that never polls — because an absent field makes an operator guess between "idle fleet", "old llama-server" and "flag is off", and those are three different problems. `off` means `--no-ui-slots` and nothing else: `--no-ui` removes the page and the stream, not the polling that feeds this document (§9). |
| `backends[].slots_age_s` | age of the last *good* `/slots` read, in `t` units; `-1` when there is none to date (never polled, no endpoint, or nothing read yet). A polled value is only ever true of its own instant, so the age is part of the value rather than a footnote. One pass stamps every backend, so healthy rows agree to a millisecond and only a backend that is DOWN (not polled: its `/slots` can only fail), slow, or failing drifts apart — which is why `meta.ui_slots_interval_s` ships beside it: an age the cadence explains is the poller breathing, and the page prints the label only when it cannot (more than two passes late), because a per-row "read 0.4s ago" that reads the same on every row describes the poller and not the fleet. |
| `backends[].slots_note` | the failure or reason, verbatim from the poller (`slots endpoint disabled (HTTP 501)`, `ConnectRefused`, …); empty when `slots_state == "ok"`. An HTML error body is the one thing the poller does NOT pass verbatim: a server's error PAGE is reduced to its own sentence (the first `<pre>`, else the tag-stripped text, whitespace collapsed, capped) because these notes land on one dashboard line and in every `/stats` consumer. |
| `backends[].props_state` | why the backend fingerprint (line below) is empty when it is empty: `ok` \| `pending` \| `unavailable` \| `unsupported`. **Always a string, in every build** — the same ladder as `slots_state` MINUS `off`, because `/props` has no flag: it is fetched unconditionally, once per healthy epoch. `unsupported` means the backend answered 404/501 — a stock llama.cpp has no `/props` at all, so this is the honest word for "will never answer", not an error. |
| `backends[].props_age_s` | age of the last read that produced (or carried) identity, in `t` units; `-1` when there is none to date. Grows freely on a healthy backend ON PURPOSE: props are fetched once at first health and again per down→up (a restart can change every field; a steady poll would re-pay ~11 KB for facts that do not move), so the age answers "when did we ask this backend who it is", and a growing age under `unavailable` says the fingerprint on screen is a memory. |
| `backends[].props_note` | the failure or reason, verbatim from the poller (`props endpoint absent (HTTP 404)`, `ConnectTimeout`, …); empty when `props_state == "ok"`. An HTML error body gets the one-line reduction described under `slots_note`. |
| `backends[].props` | the backend's own identity card, as reported by `GET /props`: `{build_info, model_alias, total_slots, n_ctx, vision, sleeping}`. Present only when the read produced at least one fact — a backend that answered 200 with an empty object said nothing, which `props_state` states instead of an invented fingerprint. `total_slots` is the slots the PROCESS started with (`-1` = not reported: stock llama.cpp does not report it), the one fact no other endpoint reveals and the reason the read exists — every busy-bar denominator in the dashboard follows the CONFIG `slots=N`, and a disagreement between the two is printed on the card beside the rest of the identity line (`config slots=1 · backend 4`, deliberately unhighlighted: a backend started with more `-np` than llmp is told to use is often a deliberate cap, so this is a fact to read, not an anomaly to announce). The document is NOT llama.cpp-standard (measured 2026-12-08: the live fleet answers it from a rewritten wrapper, 94% of the body `chat_template`), so the parse is tolerant — fields are read only when present and well-typed, wrong-typed reads as unreported, and `chat_template` is dropped AT THE PARSE BOUNDARY and never reaches a document, a log or the cache. |
| `backends[].metrics_state` | why the backend scoreboard is empty when it is empty: `off` \| `pending` \| `unavailable` \| `unsupported` \| `ok`. **Always a string, in every build.** The full `slots_state` ladder, because this read HAS a flag (`--ui-backend-metrics`, default off) and `off` is the honest word for a default build. `unsupported` here carries a wider meaning than on the two rows above: no `/metrics` route (`404`/`501`) AND a `200` in **Prometheus text** both latch, since a stock `llama-server` built `--metrics` answers this route in a format llmp does not read — "will never answer JSON here", a fact about the build, asked once, ever. |
| `backends[].metrics_age_s` | age of the last read that produced (or carried) scoreboard numbers, in `t` units; `-1` when there is none to date. Unlike `props_age_s` this is a real poll age — these values move — so a growing one says the scoreboard on screen is a memory, and `meta.ui_backend_metrics_interval_s` beside it is what tells "read 26 s ago" apart from a stalled poller. |
| `backends[].metrics_note` | the failure or reason, verbatim from the poller (`metrics endpoint answers Prometheus text, not JSON`, `HTTP 500`, `ConnectTimeout`, `HTTP 404: Cannot GET /metrics`, …); empty when `metrics_state == "ok"`. An HTML error body gets the one-line reduction described under `slots_note` — measured 2026-12-10, where a Strata 0.1.57 box with no `/metrics` route answered the dashboard's quiet line with Express's whole error page. |
| `backends[].metrics` | the backend's own scoreboard, as reported by `GET /metrics`: `{live_state, live_queued, live_running, live_waiting, live_admitting, live_outside_slots, live_tok_s, requests, prompt_tokens, reused, output_tokens, prompt_ms, decode_ms, conv_requests_reused, conv_reused_tokens, conv_parks, conv_restores, conv_evictions, conv_bytes, conv_budget_mib}` — `live_*` is the instantaneous state, the rest since-start counters. Present only when a read produced at least one fact; `-1`/`""` keep meaning "the backend did not say" (an idle box answers `tok_s: null`, and a printed `0.0 tok/s` would claim a measurement it never made). Two of these names are why the read exists and both need their exact scope: `live_state` is the BACKEND's word about itself at BACKEND granularity — measured 2026-12-08 answering `generating` on a box whose entire `/slots` vocabulary says `idle` — and `reused / prompt_tokens` is the BACKEND's own KV reuse, a DIFFERENT quantity from `totals.cache_hit`, llmp's per-request view of what the upstream reported reusing; the two are never averaged, never blurred, and the panel labels them with the backend's word and llmp's word respectively. The parse keeps only these fields: `requests[]`, `history` and `hardware` are the ~73% of the measured ~15 KB body that churns per poll and is dropped at the parse boundary, and `live.slots[]` is dropped ON PURPOSE — it carries the same blind `idle` word, and a per-slot heatmap drawn from it would launder a measured lie into a picture. The dashboard derives exactly one thing from these fields: the MOVEMENT of `conv_parks`/`conv_restores`/`conv_evictions` between consecutive fresh reads, printed as `+2 parks +1 evicts` and naming its interval (`in 4m`) whenever the poll cadence cannot explain it — the box-level KV-swap claim the per-slot view structurally cannot make. Display-side only; no field of this document changes for it. |
| `backends[].tps_smooth` / `.tps_1m` / `.tps_5m` / `.tps_15m` | tokens/s over an exponential kernel of the token **arrivals**, `∫ tokens(τ)·e^-(t-τ)/T dτ / T`, at T = 15 s / 1 m / 5 m / 15 m (top's load averages, for tokens). Fed the DELTA of each `EvRequestProgress` plus whatever `EvRequestDone` had not reached, so a token is counted once and a one-shot response that emits no progress still arrives whole. Three properties are why this shape and not a sampled ring: exact for a steady rate (the kernel's area is 1), decaying with no timer (it is a function of the instant read — there is no monitoring thread to tick), and linear (so `fleet` is the sum of the backends, exactly). The three are the page's `load 1 5 15`; `tps_now` remains the sum of per-request estimates and is kept beside them as "this instant". |
| `backends[].tps_15s` | tokens/s **counted** over the last 15 *complete* seconds: `∑ tokens in those seconds / 15`, from a ring of absolute-second buckets. Beside `tps_smooth` rather than instead of it, because the two answer with different currencies: the kernel is memoryless and therefore answers for any instant ever, at the price of an asymptotic tail (37% of a stopped fleet at one τ, 5% at three, never 0 — which is what a load average is for, and what a plot of "what happened" is not); the window reads exactly 0 within 16 s of the fleet going quiet, is exact for a steady rate with no lump bias (the kernel reads ~3% under on its shortest window) and lags by up to a second. It is what the dashboard's headline tile and the rate graph plot. Linear like the kernels, because the bucket ids are absolute seconds: the sum of the backends' `tps_15s` IS `fleet.tps_15s`. What it does NOT have is a memory — 17 seconds of buckets, so a read of an older instant from a busy meter reads 0; the kernels are the figures to read history with. |
| `backends[].tps_peak` | highest one-second bucket since process start. The divisor is the bucket's WIDTH, never the elapsed time the tokens took, because the claim is tokens-per-second. Buckets are closed by the next arrival at least a bucket later, so the newest bucket is a FLOOR: under-counting a peak needs a stream to stop mid-second, overstating one needs only a chunk flush, which is the common case. |
| `backends[].totals` | since-start ledger over completed requests: `{requests, requests_timed, tokens_in, tokens_out, tokens_cached, cache_hit, head_avg_s, usd_priced, peak_active}`. Counts, not estimates — `EvRequestDone` is exactly one event per request (§7.3) — and the token figures are the upstream's own response timings, with one translation: llama.cpp reports `prompt_n` (what it EVALUATED this turn) and `cache_n` (what it served from its KV cache) as SIBLINGS, so a warm turn reports `prompt_n = 0` and `tokens_in` is their SUM — the prompt the client sent, of which `tokens_cached` is a subset. Dividing the cache by `prompt_n` alone is how a warm fleet once printed a 3243% `cache_hit`, and pricing `prompt_n` alone priced a warm prompt as almost nothing. `usd_priced` bills the whole prompt, SPLIT BY RATE: evaluated tokens at `usd_per_m_prompt`, cached tokens at `usd_per_m_cache_read` (0.1x — what caching APIs charge a cache read; see `meta.cost`). The figure is a QUOTE of what the traffic would cost rented, which is why the field and the dashboard label say *priced* and not *saved*: no real invoice went down. `-1` (the same sentinel as `slots_detail.n_cache`) means *never measured*: an absent `cache_hit`/`head_avg_s` and a zero one are different facts. |
| `backends[].probing` | the internal-probe ledger (§7.1 measured tier, decision #39): `{requests, ok, tokens}` — decode probes this llmp sent to the backend ITSELF, and their results. Absent until the first probe fires (a fleet that never went untrustworthy reads exactly as before this row existed). These are real decodes on the box, and they are deliberately in NO other number: not `totals`, not `usd_priced`, not the dashboard's usage figures, because they bought a measurement, not a completed client request — and a ledger that makes synthetic traffic invisible is how a probe program becomes deniable. |
| `fleet` | the same seven load figures and the same ledger for the whole gateway: `{tps_now, tps_smooth, tps_15s, tps_1m, tps_5m, tps_15m, tps_peak, totals}`. The kernel is linear and so is the measured window, so both equal the sum of the backends' by construction; `tps_peak` is the fleet's OWN busiest second (it can exceed every backend's — two backends busy in the same second is one fast fleet-second) and `totals.peak_active` is the maximum of `live` across all backends at one instant, so it is neither the sum nor the max of the per-backend peaks. Inside `?view=core`: it moves every second. |
| `meta.cost` | `{usd_per_m_prompt, usd_per_m_completion, usd_per_m_cache_read, basis}` — the three rates every `usd_priced` in this document was computed at, and a human-readable statement of the assumption. The cache-read rate is *stated*, not left for the reader to guess: a quote that splits prompts by rate has to publish the split. Full document only: a `tick` frame that re-stated it would only be noise, and a rate that changed mid-conversation would be a different conversation. |
| `backends[].slots_detail` | the polled rows: `{id, state, prefill_only?, n_ctx, n_prompt, n_cache, n_predict, cache_prompt}`. Present only when there are rows. `n_cache == -1` — and likewise `n_prompt == -1` — is the adapter's "the backend did not say" sentinel and is rendered as a NUMBER on purpose: an unreported count and an empty one must not draw the same bar. `prefill_only` is emitted ONLY when `true`, and only when the state word was derived from the older `is_processing` field, whose vocabulary covers just the prompt-processing phase — there `"processing"` means *prefilling* and `"idle"` means *not prefilling*, so a slot mid-decode reads `idle` (modules/llamacpp.md §2, measured); an absent flag means the state came from a vocabulary that sees the whole request. The dashboard renders these rows AGGREGATED (v0.4: total resident, warm-slot count, capacity fill — the per-slot columns and a client-side resident-total sparkline were both retired on the evidence below) and derives two EVENT counts from consecutive fresh reads matched by `id` — `parked` (an idle slot's count changed and LANDED on a warm one: the box retained or refreshed a conversation) and `released` (an idle slot's count fell to zero unexplained by the backend's `totals.erase_count` delta), where "warm" means at least 64 tokens at the arriving end and a fall worth calling a release starts from at least 64 — nothing more, because the vendor's `/slots` counts move only at admission/park/erase and never mid-decode, and a lone request runs on the engine's solo path without ever occupying a batch slot (source-read against the vendor build, 2026-12-10; the findings note that records it stays out of this repo, as it names fleet hosts); the per-slot columns were retired on that evidence, and per-slot decode progress exists only in the vendor's `/metrics live.slots[].generated`, which llmp does not poll. The summed/diffed count is `n_cache` where present, else `n_prompt` (the same quantity as `live.slots[].held_tokens`); switching a slot's counter kind re-baselines rather than inventing a jump. Display-side inference only, labeled as inference, and no field of this document changes for it. |

KV detail comes from `GET /slots` on the backend, polled at
`--ui-slots-interval` by the health-poller thread (modules/llamacpp.md §3), and
reaches the document through the C18 gauge pull — never through a fetch on the
read path, so a wedged backend can make the panel stale but never make `/stats`
slow. A `501` is latched per backend: no slot endpoint is a fact about the build,
so it is asked once, ever.

Identity comes from `GET /props` on the backend, fetched by the same thread
ONCE per healthy epoch — at first health and again on every down→up, because a
restart can change every field while uptime changes none — and reaches the
document through the same C18 gauge pull. A `404`/`501` is latched per backend
the same way: no props endpoint is a fact about the build (stock llama.cpp has
no `/props` route at all), so it is asked once, ever. A FAILED fetch consumes
the epoch too — a backend answering 500 to a GET is a fact for this epoch, and
re-reading every tick would hammer a wedged endpoint for identity that is not
there; the retry waits for the next down→up. While down, the fetch is deferred,
not consumed: the epoch starts when the backend is Healthy again.

The scoreboard comes from `GET /metrics` — a VENDOR document, not a llama.cpp
one — polled by the same thread at `--ui-backend-metrics-interval` (default 10 s,
floor 5 s) and **only when `--ui-backend-metrics` is given**: the fleet's
measured cost is one fresh connection and ~15 ungzipped KB per backend per poll
(~478 MB/day across four boxes at 10 s), and that bill is worth what no llama.cpp
endpoint says — liveness at backend granularity, the backend's own queue depth,
and its KV-reuse ratio. The cadence is the `--ui-slots` discipline, not the
`/props` one, because these are instantaneous values and freshness IS the value:
healthy backends only, DEFERRED while down (a dead server's scoreboard can only
fail, and the panel explains that row anyway), a FAILED read keeping the last
good numbers with their real age — a scoreboard that blanks on one timeout reads
like a restarted backend, which is different and louder news. It reaches this
document through the same C18 gauge pull as the two above, so a wedged backend
can age the panel and never make `/stats` slow.

Query parameters, both optional and both **ignored rather than rejected** (an
unknown `?view=` value yields the full document, never a 400 — `/stats` is a
debugging surface and the person typing it may be typing it by hand):

- `?since=<seq>` — include `events[]` with `seq >` the given cursor.
- `?view=core` — the volatile subset only: `t`, `wall_t`, `backends`, `live`,
  `bindings`, `queue_depth`, `requests_in_flight`, `clients_active`,
  `queued_oldest_age_s`, `fleet`. This is what a `tick` frame carries (`fleet`
  moves every second; `meta.cost` does not, and stays in the full document).

**Credential lanes** (§8): `/stats` and `/stats/stream` accept **either** an API
key **or** the dashboard read token; `/v1/*` accepts **only** an API key. A
server with no key configured leaves both open, exactly as `/stats` has been
unauthenticated since v0.1 — the token protects a *protected* port, it is not a
promise to lock every port.

### 5.4 Status event model (status module — MVC)

All status reporting goes through one event bus so the console (v1), `--log-json`
JSONL (v1), `/stats` (v1), the dashboard + its SSE stream (v0.3), and a future
menu-bar app are all just Views over the same Model:

```cpp
using StatusEvent = std::variant<
  EvBackendState,    // {name, healthy, detail}
  EvRequestStart,    // {session, backend, kind, stream, req_bytes, tune?} — per
                     //  attempt; the nested `tune` object exists ONLY when the
                     //  measured tier priced the admit (decision #40), and a
                     //  priced-but-uncontested admit (the binding held) carries
                     //  `keep` with a price and nothing it compared
  EvRequestProgress, // {session, backend, tokens}      (throttled ≥1 s/request)
  EvRequestDone,     // {session, backend, status, ttft, dur, tokens, tps, flags,
                     //  prompt_n, prompt_ms, cache_n, k_admit, k_end} — raw
                     //  perf signals (decision #33): -1 = upstream silent;
                     //  k_* = backend active slots incl. self at admit/done
  EvQueue,           // {backend|""=global, depth}      (join/leave, from Router)
  EvQueueTimeout,    // {session, backend|"", waited}   (429 path, from Router)
  EvAlert,           // {code, severity, detail}  one-shot runtime anomalies:
                     //  all_backends_down, erase_failed, slots_unsupported,
                     //  evict_queue_overflow, probe_iteration_overrun,
                     //  state_write_failed (M6b §5.6), perf_drift_suspect
                     //  (M6c perf.md §3: Warn rising edge, Info recovery)
                     //  (from Router/adapters/ticker/HealthPoller/app).
                     //  Retired v0.4.1: slot_count_mismatch — a /props
                     //  total_slots that disagrees with config slots is a card
                     //  fact the dashboard prints, not something to announce
  EvSessionBound,    // {session, backend, reason: prefix|load|spill}
  EvSessionEvicted,  // {session, backend, reason: ttl|lru|backend_down}
  EvTuneProbe,       // {backend, ok, tps, tokens, ms | err} — the tuner asked a
  EvTuneTrust,       //  box for its rate; a belief crossed the trust gate; the
  EvTuneMigrate,     //  veto moved a bound session (with its ratio); a
  EvTuneFit>;        //  concurrency curve appeared or shifted (decision #40)
class StatusSink { virtual void emit(const StatusEvent&) = 0; };  // non-blocking
class StatusModel : public StatusSink { Snapshot snapshot(TimePoint) const; };
class FanoutSink final : public StatusSink {  // composition (decision #33):
  FanoutSink(std::vector<StatusSink*>);       // delivers to ALL targets in
};                                            //  order; app wires the perf tap
class View { virtual void render(TimePoint, StatusModel&) = 0; };  // own thread
```

Emitters: `core` (backend state, queue, bind/evict, the migration veto), `proxy`
(request lifecycle), `llamacpp`/ticker (`EvAlert` anomalies; health outcomes via
core; the measured tier's probe and trust edges). Console rendering format is
pinned in `modules/status.md` §3. t/s figures are
approximations (SSE-event-rate window for live requests; prefers llama.cpp's
`timings.predicted_per_second` when the response carries it).

**The tuner's own actions are facts (M7.1, decision #40).** The four `EvTune*`
records and `start.tune` exist at exactly one tier: `--tune=measured` emits them,
every lower tier emits neither, and an unstamped `start` serializes
byte-identically to its pre-audit form — the existence rule that keeps the lower
tiers frozen (§7.1). They are low-cadence by construction (`probe` at
`--probe-interval`, floor 5 s; `trust` and `fit` are edge triggers the app ticker
drains; `migrate` only when §7.1's veto actually moves a session), so they ride
the bus ungated by `--log-level` like every other event here: the JSONL stream IS
the durable audit record, and a trail that omits the tuner's own decisions, its
discards and its moves is a brochure. `start.tune` is the decision's own
explanation, stamped by the selection loop as a read-only byproduct (never an
input to it): `via` names the knowledge that priced the winner (`hot` bin,
`belief` posterior, `prior` formula), `price` is the winner's score — **predicted
tok/s for the WHOLE TURN**, §7.1's `tokens_est ÷ (tokens_est÷tps + t_pre + t_que)`,
with `× exp(C·σ)` when belief-priced, and `× --warm-penalty` while the winner
holds ANOTHER session's cache inside `--cache-reserve` (§7.1's reservation, post-multiplied
on the finished score) — `runner` + `ratio` the box it beat and by
how much, and `alt_hint` / `alt_rr` what the naive baselines' box would have been
worth **under the same
score**: the static hint argmax `speed/(active+1)` (the operator's words priced at
the load they cannot see) and the round-robin continuation. `div_hint`/`div_rr`
appear when a baseline would have chosen a different box. A baseline with no
priced candidate is simply absent. A `keep` flag marks an admit the tier priced
but did not CONTEST: the session's binding held and affinity outranks scoring, so
there is no runner-up and no baseline to compare, yet the request was still billed
at that box's current score — and since a prefix-bound workload takes this path for
most of its requests, an audit that recorded only contests would leave the fleet's
majority traffic unexplained. `keep` appears on no other row, and a lower tier's
`start` carries no `tune` object at all, priced keep included. Read the units before drawing a
conclusion: `price` is a TURN rate while `done.tps` is the backend's DECODE rate,
so on any fleet that prefills `tps` beats `price` and calling that a bias would be
reading one's own confusion — and because `t_pre`/`t_que` are not themselves
stamped, the decode rate a score implies is only recoverable as a LOWER bound
(`price` is that bound with no overhead removed at all). The reservation factor is
the term most likely to be mistaken for a belief error, because a box with more
slots than the fleet has sessions applies it to nearly every placement — it is the
normal state of a busy fleet, not an edge case. The factor is not stamped, but
`warm_holder` is whichever session most recently admitted or released on that box,
which is exactly what the `start` and `done` records ARE, so a reader can rebuild
it from the stream: `scripts/tune-check.py` does and divides it out before
inverting, printing how many of its rows were penalty-priced and how many sit on a
box whose holder predates the log (unknowable, so left uncorrected).
is the reference reader: it states the bound, and keeps the inference-free
comparisons (probe vs solo `tps`, price vs `tokens ÷ dur_ms`) separate from it.
These per-decision numbers are the audit's cheap half; the ledger half
(`perf.tuning`, §5.6) counts them and quotes
what the alternatives would have cost the same traffic — quoted, not billed.

The `EvAlert` **code list is a shared enum across llmp variants**. This set
produces the five codes above; the poll (v2) variant additionally produces
`loop_exception`, `loop_stall`, and `bp_stall` — reactor mechanics that only
exist there, defined in that spec set and deliberately not here.

Boundary rule reconciling "everything through the bus": **events carry facts and
state changes** (requests, backends, sessions, alerts); **`util::log` carries
process lifecycle and programmer-facing diagnostics** (startup banner, config
errors, internal debug chatter). Module code must not render user-facing status
state directly to console/JSON.

**Delivery envelope (§5.3 `events[]`, `--log-json` JSONL, and the dashboard
stream are the same record).** The bus event itself is a fact with no identity;
`StatusModel` stamps each one a monotonic `seq` (per process, starting at 1) and
the steady-clock `t` of arrival as it stores it in the catch-up ring. Any
serialized event is therefore `{seq, t, ev, …fields}` — one field mapping
(`event_fields()`) feeds both the JSONL line writer and the stream frame writer,
so a record cannot mean one thing in a log file and another thing on the wire.
`seq` is the reader's resume cursor (`?since=`, SSE `id:` / `Last-Event-ID`), and
because it restarts at 1 when the process does, a cursor **ahead of everything
this process has issued is not a resume point** — it belongs to a previous run
and is treated as no cursor at all (a reader that trusted it would wait forever
for events it had, from its own point of view, already seen).

### 5.5 Inter-module communication matrix (the contract checklist)

Every cross-module call channel. New channels require amending this table
(review checklist, same as §4.4).

| # | Producer → Consumer | API / channel | Payload | Trigger | Locks |
|---|---|---|---|---|---|
| C1 | accept→worker (http) | `Server::Handler(req&&, Sink&)` | parsed request + streaming sink | request arrival | L1 |
| C2 | proxy → core | `make_digest`, `AffinityIndex::resolve` | body JSON → digest; digest → hit | per request | L3 |
| C3 | proxy → core | `Router::acquire(RouteRequest{exclude}, timeout, CancelFn)` — blocking wrapper over `try_acquire(…, timeout, AdmitFn)`; wrapper resolves its ticket via `cancel_ticket`/`expire_ticket` | session, digest, model, excludes | per request + each retry | L3 for kernel ops (wrapper blocks on ticket-local L8 in ≤ 250 ms slices; hangup probes ≤ 4/s/waiter; `AdmitFn` fires after L3 release) |
| C4 | proxy → core | `Lease` (RAII), `.backend_ref()`; ticket resolution `cancel_ticket(TicketId, why)` (hangup/stop) — proxy's only kernel mutation outside acquire/release | placement decision; release on dtor; ticket abandon | admit / request end / queued-hangup | L3 (release runs the admission pass) |
| C5 | proxy → core | `AffinityIndex::index / touch / add_ref / drop_ref` | session, digest, backend | admit, finish | L3 |
| C6 | proxy → http | `Client::post_stream(path, headers, raw body, on_head, chunk_cb, cancel)` | raw bytes out; **head at receipt via on_head (#22)**, chunks live | per forward/attempt | L2 (checkout only) |
| C7 | http → proxy | `SseObserver::on_event(data_payload)`, `done_seen` | raw `data:` payloads (observation) | streamed chunks | none (worker-local) |
| C7b | proxy → json | parse final SSE `data:` payload / buffered body for `usage` + `timings` (predicted_per_second AND the perf signals prompt_n/prompt_ms/cache_n — C7c, modules/perf.md §5) | tps/usage resolution + PerfModel raw inputs (proxy OWNS this parse) | stream end | none (worker-local) |
| C8 | proxy → status | `emit(EvRequestStart/Progress/Done)` | lifecycle facts (Start per attempt, Done once) | steps 6/8/9 | L3-free → L4 |
| C9 | core → status | `emit(EvBackendState/EvQueue/EvQueueTimeout/EvSessionBound/EvSessionEvicted)` | state facts | transitions, queue join/leave, timeout | L3 → L4 |
| C10 | core → app → llamacpp | **`EvictSink`** (`std::function<void(EvictNotice)>`, non-blocking) injected into `AffinityIndex` by app; app-owned bounded queue (cap 256, drop-oldest + `EvAlert(evict_queue_overflow)`), drained by T3 ticker | {session, backend, reason} | `sweep()` TTL/LRU and `evict_backend()` (backend death) both deliver here | L3 → **L6** (sink queue); overflow alert L6 → L4 |
| C11 | ticker → llamacpp | `Adapter::erase_idle_slots(err, now)` (skips `BackendDown` notices) | erase actions | `--erase-on-evict`, debounced on injected clock | L2 |
| C12 | ticker → core | `AffinityIndex::sweep(now)` | triggers C9 + C10 | every `--tick-interval` | L3 |
| C13 | poller → llamacpp | `Adapter::probe_health`, `refresh_models` (dedicated non-pooled conns, whole transaction bounded by `--probe-timeout`) | health bool+err; model ids | dual cadence (§ llamacpp §2) | none (bypasses L2 pool; own fd, poller-thread-local) |
| C14 | poller → core | `Router::on_health(id, ok, err, now)` | outcome → state machine + C9 + C10 | every probe result | L3 |
| C15 | poller → llamacpp | `ModelRegistry::update(id, model_ids)` | refreshed model lists | startup + every `health_interval×4` | **L7** (leaf) |
| C16 | proxy → llamacpp | `ModelRegistry::oai_models_document()` | `/v1/models` response | GET /v1/models | **L7** (leaf; no other lock held) |
| C17 | proxy → status | `StatusModel::snapshot()` → `render_stats()` | `/stats` response body | GET /stats | gauges-before-L4 (§4.4) |
| C18 | app gauges → status | pull: `Server::active_conns()` (L1), `Router::snapshot()` + `Router::queued_oldest_age(now)` (L3; `active`, per-backend `oldest_lease_age_s`, `queued`), `AffinityIndex::size()`, `Adapter::erase_count()/last_erase()` | numeric gauges | before each L4 acquisition | see §4.4 |
| C19 | status → views | `View::render(now, model)` | rendering pass | view tick / notify | L4 read |
| C20 | ticker → http | `Client::reap_idle(now)` | close idle pool conns | every tick | L2 |
| C21 | signal → all | `util::stop_requested` atomic + wakeup pipe; `Server::stop()` | shutdown | SIGINT/TERM | atomics (§4.4 whitelist) |
| C22 | proxy → perf (app-wired fan-out, decision #33) | `status::FanoutSink{StatusModel, app::PerfTap}` → `PerfModel::ingest(backend, Sample)` | extended-Done raw signals: upstream timings + `k_admit`/`k_end` | per Done (only when the app wires a tap; Deps pointers null ⇒ channel absent) | **L9** (leaf); L3-free, same emit context as L4 |
| C23 | ui → status | `StatusModel::snapshot(now)` + `events_since(seq)` + `events_newest()` (`ui::stats_document` is the one builder for `GET /stats`, snapshot frames and tick frames) | the whole document, or `?view=core` | per `/stats` request; per stream frame cadence (`--ui-interval` ticks, a full `snapshot` re-baseline every 10 s) | L4 read, gauges-before-L4 (§4.4). A snapshot frame's `id:` is read out of the **same** `events_since` call that produced its `events[]`, so a cursor can never be advanced past events that were not delivered |
| C24 | ui → http | `Sink::write_chunk` (SSE frames) + `Sink::set_write_abort(pred)` (L1 server consults it before every socket write) | `snapshot` / `tick` / `event` frames, `: ping`, `retry:`, `id:` | one connection worker per open stream, for as long as the tab lives | none in ui (its slot counter is a CAS, no lock); L1 per write, released between slices. A stream that never aborts would pin a worker for the full 30 s write budget |

Ownership notes: `RequestRecord` is **owned by status** (the store); proxy only
supplies `EvRequestDone` field values. `PromptDigest` is produced by core
(`make_digest`) and consumed read-only by proxy/status (never mutated after
creation). No module reaches into another's internals; the only injected
callbacks are `Server::Handler`, `chunk_cb`, `EvictSink`, gauge providers,
`StatusSink`, and the kernel's `AdmitFn` (ticket completion; §5.2/§7.2
exactly-once + never-under-L3 rules) — all listed above.

### 5.6 Performance model (perf module, self-tuning program M6a — decision #33)

`perf::PerfModel` turns the raw signals riding on every `EvRequestDone`
(upstream `timings` + llmp's `k_admit`/`k_end`) into per-backend,
per-concurrency-bin EWMA statistics. Pure logic, injected clock, one leaf
mutex (L9). The extended `done` record IS the sample record (no separate perf
event); the app wires `PerfTap` through a `FanoutSink` (C22) and, while the
Pipeline `Deps.perf` pointer is set, `GET /stats` carries an extra top-level
`"perf"` section — `PerfModel::snapshot_json`, which doubles as the M6b
persistence serialization. **Tier gate (M6c, decision #35):** those pointers
are set only at `--tune != off` — at the default tier nothing is tapped, no
`"perf"` section renders, no state I/O runs (`--state-file` there is a
validate error). The speed tier reads hot bins through the core's pure
`MeasuredSpeedSource` interface (§7.1); the load tier adds
`core::PlacementOracle` — `tps_at(k)` at the candidate's k_after,
`prefill_tps(name)` and the deployment-wide `gen_tokens` (root-level snapshot
key since M6d, persisted with its own `age_s`; the state doc stays `ver:1` —
additive keys are compatible both ways) — bridged by one app adapter
(`PerfPlacementOracle`). `PerfTap` additionally edge-triggers
`EvAlert(perf_drift_suspect)` (Warn rising / Info recovery, debounced per
backend; the model only reports via `drift_suspect(name)`).
**Persistence (M6b, plan §6):** `--state-file` (opt-in, no
magic paths; unset ⇒ zero file I/O) makes the app write
`{ver:1, saved_ts, backends:{name:{…,url}}}` atomically (tmp + rename) on
`--state-save-interval` (default 60 s) and once after the shutdown joins;
write failure = `EvAlert(state_write_failed)` + continue. Load runs once at
startup before serving: missing/corrupt/unknown-version ⇒ cold start + one
INFO; entries for unknown backend names or **changed URLs are discarded**
(identity = name, decision #30); wall-clock elapsed since `saved_ts` is
added to each entry's `age_s` (steady clock cannot cross restarts), then
`PerfModel::load_json` applies the half-life weight discount and drops
samples older than `--stat-ttl` (default 7 d). The file never contains
prompt content. Unwired (the pointer default) ⇒ `/stats` byte-identical to
v0.1.1 and no stats state beyond the StatusModel's own. Contract:
[`modules/perf.md`](modules/perf.md). Routing use: `--tune=speed|load|cache` (§7.1).

**Bindings persistence (M6f, plan §7, decision #38):** `--persist-bindings`
(requires `--state-file`) adds a root-level `bindings` array to the SAME
atomic doc — `[{session, backend(NAME), full:"<32 hex>", chain:["<32 hex>"
…], age_s}]`. Hashes only (privacy invariant intact); `ver` stays 1, so old
and new binaries interop both ways (unknown root keys ignored). Chain needs
no extra cap: the §6.2 cost bound (#28) keeps it ≤ 64. Save reads the index
through `for_each` (the leaf lock — §4.4); reload runs once at startup and
rides the NORMAL `index()` path with a synthesized `PromptDigest{full,
chain}` — `canonical` is never consulted there — so restored bindings emit
ordinary `bind(load)` records and drive direct-admit like live ones. An
entry's `age_s + (now − saved_ts) ≥ --session-ttl` drops it at load (the
disk copy is simply already expired; the TTL sweep keeps runtime eviction
ownership), survivors restart `last_seen` at boot (documented grace). No
URL cross-check here, unlike perf stats: stale KV is HARMLESS — a stale
binding mis-routes at most one request, which re-binds. Flag off ⇒ the
array is neither written nor read; `--tune=off` still means zero file I/O.

**Measured submodel (M7, decision #39).** At `--tune=measured` the model carries,
beside the bins, the per-backend Kalman posterior over `ln(solo tps)` that §7.1's
measured tier reads — same leaf mutex (L9), NO new lock, and no new per-request
data source beyond `ingest` (the O1 update is a second use of the same sample).
Two pushes come from the app ticker, which owns the clock: `observe_activity(name,
active, now)` per tick feeds the k̄ integrator (time-weighted active mean, exact
under the sole-access premise), and `observe_scoreboard(name, output_tokens,
decode_ms, now)` delivers each moved `/metrics` totals read; the model computes
the O2 delta itself (counter DECREASE = backend restart ⇒ baseline reset, never a
negative observation). `measured_rate(name, k, tps, sigma_log)` answers only under
§7.1's trust gate and returns the posterior mean carried through the fitted
concurrency ratio — the optimism multiplier is applied CORE-side (policy.hpp),
never baked into the estimate. The concurrency-curve fit is a layer over the bins
(hot bins only, knot at the backend's `slots=`, §7.1); classes pool fits through
`set_measured_class(name, class, pool_level)` — explicit `class=` also centers the
level prior, a /props fingerprint match pools shape only. Snapshot serializes an
additive per-backend `measured` object (`level_tps`, `sigma_log`, `n_eff`,
`trusted`, `band_lo_tps`, `band_hi_tps`, `confidence`,
`curve{alpha1,alpha2,fitted}`) — `ver` stays 1 and both directions
ignore the key when absent.

**The prefill fit (#41).** Also measured-tier only: a per-backend two-parameter
fit of the line the box's own timings describe,
`prompt_ms = floor + prompt_n ÷ rate` — five exponentially-discounted sufficient
statistics (`n, Σx, Σy, Σx², Σxy`; `x = prompt_n`, `y = prompt_ms`) fed ONLY from
the ratio Ewma's own guard (`prompt_n > 0`, `prompt_ms/1000 > 0`) and discounted
by the slow half-life's own `0.5^(dt/half_life)` — recency dominates without the
history buffer the module's pure-logic contract forbids, and a sample whose sums
would land non-finite is rejected without counting it (`Ewma::update`'s boundary
doctrine; a NaN sum is permanent under decay). `prefill_tps` answers the derived
rate `1000/slope` at this tier with NO ratio fallback — an unfitted fit says
false and the caller owns the fallback, because the fallback's number is the
defect itself (the mix-converged ratio, perf.md §3). `prefill_floor(name, out_s)`
answers the derived intercept in seconds. Reads DENY rather than clamp: the fit
needs slope > 0, intercept ≥ 0 and a real x-spread (`den = n·Σx² − (Σx)²` must
clear a relative epsilon of its own scale, because constant `prompt_n` survives
cancellation only as rounding dust) — a negative floor is denied, never clamped
into a score, since a negative floor would SUBSIDISE moving. The gates are a
ladder derived once in the constructor — fitted at `2·--tune-min-samples`, the
floor read at `2·` that (a level the score CHARGES needs more evidence than a
rate it divides by); an explicit `Config` value outranks. Below the measured
tier everything is the frozen ratio path: `bp.prefill` is still fed there,
`prefill_tps` stays the ratio EWMA verbatim, `prefill_floor` answers false, and
no fit key renders. Persistence rides the existing `prefill` key additively
(`ver` stays 1): the snapshot renders `floor_ms`/`n`/`fitted` and the five sums
when measured, `load_json` discounts every sum by the same age factor the rows
take — so the derived rate and floor are age-invariant while confidence decays
(the floor goes cold before the rate, its gate being 2× the fit's) — and
`fitted` is never seeded, only re-derived: a saved document cannot fabricate a
fit. No CLI flag was added (§9); the decision, its measurement and its honest
limits live in perf.md §3.

**The tuning audit (M7.1, decision #40).** The measured tier keeps a ledger of
its own performance, in the same snapshot under the same leaf lock, and it exists
only at `--tune=measured` (`cfg_.measured` gates every key below, exactly like
`measured` itself). The keys it adds:

| key | meaning |
|---|---|
| `perf.backends[].tps_by_k[].avg_out` | mean completion length (tokens) of the samples in that bin — the evidence's SHAPE, so "this box's k=1 number came from 3-token answers" is readable rather than assumed. Emitted only where that bin has samples. |
| `perf.backends[].measured.{band_lo_tps,band_hi_tps,confidence}` | the posterior in operator words instead of filter words: `exp(μ±σ)` projected to `now`, and `reliable`/`learning` for the SAME gate placement consults (§7.1 trust), so the panel and the router can never disagree about trust. |
| `perf.backends[].audit` | the EVIDENCE ledger, present whenever there is any — including for a backend with no belief, whose whole story is "traffic too short to measure". `samples{client,probe,scoreboard}` counts the three witness channels that moved the belief; `rejected{noise_gate,unattributed,counter_resets}` counts the evidence that was thrown away and why (a refusal is a different fact from silence); `lengths_used` / `lengths_rejected` are six output-length buckets — `<20, <64, <256, <1024, <4096, ≥4096` tokens, powers-with-halves around the noise gate (`--tune-min-samples`, default 20) — because request length is not a pricing input (the curve prices CONCURRENCY; decode tok/s barely moves with length) but it IS evidence quality: how much noise a sample carried and whether the gate admitted it. So the operator sees WHAT the traffic is before reading what it proved. |
| `perf.tuning` | the fleet ledger: `placements{total,hot,belief,prior}` (how the tuner priced its winners), `migrations`, `disagreement{hint,roundrobin}` (how often a naive baseline would have chosen another box — model-free, and the honest half of the comparison), `trust{trusted,believed}` (standing over the backends that have beliefs at all; a box with no belief is UNSEEN, not "learning"), `calibration{n,bias_pct,consistency}` and `quote`. |
| `perf.tuning.calibration` | measurement of the measurer, free: each fusion records its INNOVATION (ν = observation − prediction) and the variance the belief predicted for that error BEFORE the update consumes it. `bias_pct` = `(e^mean ν − 1)·100`, the systematic direction the beliefs miss; `consistency` = mean ν² ÷ mean predicted variance, ≈1.0 when the σ a box reports is the σ reality delivers, >1 when it is too sure of itself. Pooled over backends, from fusions that already happened — no extra probes. |
| `perf.tuning.quote` | "what the same traffic would have cost the naive policies": each stamped placement parks its winner's price and both baselines' prices; each `done` turns its real token count into predicted milliseconds for each world (`tokens ÷ price`), and the ledger publishes `tokens` plus `tok_s.tuned` / `.hint{tok_s,tokens}` / `.roundrobin{tok_s,tokens}`. Each alternative quotes over the requests it could price, so its own token count is printed beside its rate. **Quoted, not billed** — the `usd_priced` doctrine (§5.3): the alternative worlds are priced by the same scores that decided, so the quote inherits the tuner's own beliefs and says so. What costs nothing and carries no circularity is `disagreement` and `calibration` above; the quote is the indicative figure, not the invoice. |

The quote's price stash is a bounded FIFO (512 sessions, oldest dropped): a
placement whose request never completes, or completes after the stash moved on,
is simply unmatched and contributes no arithmetic — a quote that skipped a
request it could not price is honest, one that guessed would not be. Like the
per-bin evidence counts, the audit and tuning ledgers are process-lifetime:
snapshot_json writes them into `--state-file` documents (additive, `ver:1`,
ignored on load in both directions), but the durable record is the JSONL stream
(§5.4), which is exactly why the events carry the same facts.

## 6. Prefix Affinity — matching llama.cpp semantics

llama.cpp (verified against master, Oct 2026):
- `-np N` slots, no client identity; a request is matched to the slot with the
  **longest common prefix** (LCP) of tokenized prompt; `-sps` (default 0.10) is a
  minimum-similarity threshold; excess conversations LRU-evict slot caches (cost:
  re-prefill; never an error).
- `cache_prompt` (default true) reuses the slot prefix; `--cache-ram` (default
  8192 MiB) is a RAM prompt-cache with LRU; `--cache-idle-slots` moves idle slot KV
  to RAM cache; known open bugs restoring wrong content (#27148, #30961).

llmp mirrors this at proxy granularity:

### 6.1 Canonical text (the affinity key)

**Semantics: blacklist.** The canonical text covers the request body **minus** a
fixed volatile-key set; every other key — including unknown/future ones —
affects the digest (conservative: an unrecognized key that changes the rendered
prompt must break affinity, and we cannot enumerate future keys).

- **Volatile keys (never affect the digest):** `{stream, max_tokens,
  max_completion_tokens, n, temperature, top_p, top_k, min_p,
  presence_penalty, frequency_penalty, seed, stop, user, logit_bias,
  logprobs, top_logprobs}` plus any key starting with `llmp_`.
- **Key order is significant and defined:** canonical serialization uses **the
  key order in which the body was parsed** (`json::Value` preserves insertion
  order; the canonicalizer walks that order — no key sorting anywhere). Two
  bodies identical except key order hash differently; this is stated, tested,
  and accepted (real clients serialize deterministically).
- **Chat canonical form:** for each message, `role 0x00 content 0x01`, where
  `content` is its canonical serialization (string as-is; parts array canonical
  JSON); **then message `name` (if present) as `name 0x02`, and `tool_calls` /
  `tool_call_id` (if present) as their canonical JSON followed by `0x03`** —
  tool-call turns change the rendered template and must not alias plain turns.
  Messages are joined by `0x04`. Then, in body order, the canonical JSON of any
  of `tools`, `tool_choice`, `response_format`, `chat_template_kwargs`,
  `reasoning` / `reasoning_effort` / `reasoning_budget` that are present.
- **Completions canonical form:** the `prompt` — string as-is; a token array
  joined as decimal token ids with single `,` separators (pinned); mixed arrays
  per element (string raw, number decimal) with no separator; object form
  (`prompt_string` + multimodal) → `prompt_string` then canonical-JSON of the
  multimodal references. `input_prefix`/`input_suffix`/`suffix` when present are
  appended after `0x05` separators (they render into the prompt).
- Changing sampling params must NOT break affinity (cache survives them);
  changing tools/messages/tool_calls MUST break it (template output changes).
- **Digest failure path:** body is not a JSON object, or a chat body has no
  `messages` array, or a completions body has no `prompt` → HTTP 400
  `invalid_request_error` (proxy); no digest is produced and nothing is routed.

### 6.2 Checkpoint chain

128-bit-strength hashes (two independent 64-bit hashes concatenated: FNV-1a +
a wyhash-style mix; pinned by golden vectors) at `prefix_block`-byte
boundaries: `chain[i] = H2(canonical[0..(i+1)*B])`, plus `full = H2(canonical)`.
Lookup walks from deepest checkpoint to shallowest and takes the **deepest
hit**.

- **Cost cap (decision #28):** `prefix_block` is a *floor*, not a fixed stride:
  the effective block is `max(prefix_block, next_pow2(ceil(len / 64)))`, which
  bounds the chain at ≤ 64 entries for any prompt size. (Fixed-`B` checkpointing
  re-hashes the whole prefix per block — ~len²/(2B) bytes — seconds per request
  on 100 KB+ agent prompts.) Every emitted checkpoint remains *exactly*
  `H2(canonical prefix)`; power-of-two growth nests boundaries, so chains from
  differently sized requests in one conversation still share values at shared
  boundaries and resolve-by-value is unaffected. For len ≤ 64 KiB with the
  default `B` the rule is inert: recorded digests stay byte-identical.

- Ambiguous hit (multiple live bindings share a shallow checkpoint — e.g. two
  OpenCode agents with identical system+tools block) → resolve to the binding
  with the deepest own-chain; if still tied, treat request as unbound
  (load-based placement) and bind it as new at its own full depth.
- Coarser than llama.cpp's token-level matching by design; fine-grained
  partial reuse is still performed by llama.cpp itself once routed.

### 6.3 Binding lifecycle

Bind at admit (not completion) so concurrent turns of one conversation
co-locate. `last_seen` refreshed on admit and finish. **Re-indexing with a
shorter/different-prefix digest REPLACES the session's checkpoint chain**
(stale deeper entries dropped; the session is re-pinned at the new prefix).
Sweep evicts at `--session-ttl` or beyond `--max_bindings` (LRU) — mirroring
llama.cpp's TTL-less RAM-cache LRU with an added TTL for llmp-side hygiene.
Eviction emits `EvictNotice` via the `EvictSink` (§5.5 C10).

### 6.4 No client-supplied identity (v1)

Session identity is **derived, never declared**: id = `p<full.a hex>` of the
request digest (§6.1/§6.2). Client-declared identity was considered and
rejected twice over — IP (one OpenCode instance runs many agents) and an
`X-LLMP-Session` header override (OpenCode can only send *static per-provider*
headers; a shared constant would collapse every conversation into one pinned
session and silently defeat load balancing). The computed id is still sent
toward backends as `X-LLMP-Session` — outbound debug header only, never an
input. Should a per-conversation-header-capable client ever appear,
reintroducing an override requires amending this section and adding a
collapse heuristic (one header id accumulating many mutually-divergent digests
≈ misconfiguration → `EvAlert`).

### 6.5 Context compaction

OpenCode summarizing history changes the canonical prefix wholesale →
deepest-hit fails → new binding (via the §6.3 replace rule). Honest: llama.cpp's
cache is equally invalidated.

The un-bound session then decides where to live by ORDINARY scoring — which is
why compaction-time migration needs no dedicated mechanism (decision #39): at
`--tune=measured` the reopened session lands where the posterior says it is
fast, and re-binds there like any first turn. The bound-branch veto of §7.1's
migration note is the complementary case — a session whose context is NOT
compacted but whose bound box has measurably degraded; the two together cover
migration between and within conversations.

## 7. Routing & Queuing

### 7.1 Scoring (StaticWeightPolicy, default)

```
candidates = { b healthy, active(b) < b.slots }
base(b)    = speed(b) / (active(b) + 1)          // per-request share of backend rate
if warm_penalty_enabled and b.warm_holder
   and b.warm_holder != this session and now - b.warm_since <= cache_reserve:
             base(b) *= warm_penalty
select max; tie-break: fewer active → least recently used (b.last_used) → cfg.name
```

`warm_holder`/`warm_since` are set at **admit** and **refreshed at lease
release** (a cache is complete when the request *finishes*; the reservation
window runs from then — this is what makes step 8 below resolve as narrated).
Warm state is independent of binding TTL: the window is `--cache-reserve`, not
`--session-ttl`.

Motivating-example trace (jaguar speed 2.0/slots 2; taddies 1.0/1; defaults;
in-flight status per narrative — the fake-clock choreography is pinned by
`test_router_motivating`):

1. **A** (new): jaguar 2.0 vs 1.0 → **jaguar** (warm_holder=A).
2. **B** (new): jaguar 2.0/2 = 1.0, warm(A) → 0.25; taddies 1.0 (never used, no
   warm holder); tie between taddies → equal active → equal `last_used` →
   lexicographic name → **taddy-1**.
3. A finishes: jaguar lease released → warm_holder=A, warm_since=now.
4. **C** (new): jaguar idle but warm(A) → 2.0 × 0.25 = 0.5; taddy-2 idle,
   never-warm → 1.0 → **taddy-2**.
5. **D** (new): taddies full (`active == slots`) → only candidate → **jaguar**
   (warm_holder=D; A's slot-0 cache coexists at np=2 — sharing costs speed, as
   narrated).
6. B and C finish → warm: taddy-1=B, taddy-2=C (refreshed on release).
7. **B** returns: binding hit within `--session-ttl` → **taddy-1**.
8. **E** (new): jaguar `active(D)=1` → 2.0/2 = 1.0, warm(D) → 0.25; taddy-2
   `active=0`, warm(C, within cache-reserve) → 0.25; tie → **fewer active** →
   **taddy-2**. ✓ (Mechanism note: if D had already finished, jaguar scores
   2.0 vs penalized-warm 0.25 and E gets jaguar — the narrative requires D in
   flight; the integration test pins the choreography and asserts both
   variants.)

`SelectionPolicy` is a virtual interface (`affinity_target()`, `affinity_info()`
M6d, `score()`);
**Speed tier — `TunedPolicy` (M6c, self-tuning.md §5, decision #35).** Same
formula, one substitution: `speed(b)` resolves through a protected virtual
`static_hint(b)` — the base is the `speed=` hint; the speed tier returns the
**hot** measured `tps@1` when available (else the hint). `MeasuredSpeedSource`
(core, pure interface) keeps core dependency-free; the app adapts
`perf::PerfModel` to it (k=1 bin only at this tier). Filters, warm penalty,
active degradation, and tie-breaks are the code path above verbatim — one
implementation, no fork — and a cold model yields the exact v0.1.1 table
above (invariant: cold stat ⇒ static formula; `--tune=off` never constructs
this policy at all). The hot read runs under L3 and must stay a short leaf
read (perf.md §4). Rationale: a lying `speed=` hint stops mattering once a
backend has real samples; placement becomes `measured_tps/(active+1)`, so a
quiet box whose measured rate beats another's hint wins without any scheduler.
`test_tuned_policy` pins the math; `test_tune_placement` pins the flip.

**Load tier — `LoadPolicy` (M6d, self-tuning.md §15, decision #36).** Scores
predicted effective THROUGHPUT so the kernel's MAX law and the tie-break
chain above stay verbatim: `score(b) = tokens_est ÷ T(b)` where

```
k            = active(b) + 1                          // this request = stream #k
tps(k|b)     = hot tps@k       else speed(b)/k         // cold prior = §7.1 law
tokens_est   = hot gen_tokens  else 128                // deployment-wide mean
uncached_tok = (canonical.len − hit_bytes) ÷ 4         // hit ONLY on the
                                                       // affinity backend
prefill_term = prefill hot ? uncached_tok ÷ prefill_tps(b) : 0
queue_term   = b.queued_hint × (tokens_est ÷ tps) ÷ b.slots   // bound-FIFO wait
T(b)         = tokens_est ÷ tps + prefill_term + queue_term
score        = (tokens_est ÷ T) × warm_penalty-if-due — or VERBATIM §7.1
               when both extra terms are 0 (pure rate swap, same ops)
```

ALL-COLD is the §7.1 table **bit-identically**: no prefill (cold), no queue,
prior = `speed/(active+1)` — the same division and the same warm multiply,
hence the same ties and the same tie-break outcomes (`test_load_policy`
asserts exact doubles, incl. slots beyond the 8 perf bins where the cold
prior must stay unclamped). **Visible behavior change** (the feature): a
flat-curve box under load keeps its per-stream rate, so `tps@2` can beat an
idle box's rate and a second agent lands on the busy box; a reciprocal box's
`tps@2` halves and traffic moves off it — both pinned by
`test_tune_load` against mock `--load-curve flat|reciprocal` (decision #31
curves). `hit_bytes` reaches the policy as `RouteRequest.affinity`, stamped
by the Router from ONE `affinity_info()` resolve (`AffinityIndex::Hit.depth`
→ `hit_bytes_for`, §6.2 chain geometry) — `score()` remains pure (§7.1),
and the `Backend::queued_hint` projection is stamped in `best_locked` under
L3 for the scoring pass only. `PlacementOracle` (tps_at/prefill_tps/
gen_tokens, all hot-gated) keeps core dependency-free; the app adapts
`perf::PerfModel` (perf.md §5). Queued-ticket synth decisions (no digest)
omit the prefill term honestly.

**Cache tier — `CachePolicy` (M6e, self-tuning.md §17, decision #37).**
Load scoring unchanged, except the BINARY warm penalty (the `×warm_penalty`
above) is replaced by the arithmetic exactly where that arithmetic exists:
the stay-warm cost is the congestion the request itself pays at `tps@k+1`
(already in T) and the move cost is the full-prefill charge every non-holder
candidate carries (already in T). The binary factor is dropped for a
candidate ONLY when the pair is priced — digest present (prefill exists to
charge), hot `prefill_tps` AND hot `tps@k_after` on THAT candidate, and a
real cache relationship: the request's chain hit lands on this candidate
(shared-prefix teams stop paying a stranger's reservation fee — defensive:
with affinity resolving, the Router's direct-admit path normally bypasses
scoring anyway), or the pass is a **bound-overflow spill**
(`RouteRequest.bound_overflow`, stamped by the Router when the bound backend
is full — the request was evicted by capacity, not contesting a
reservation). Per-candidate gating: an unmeasured box keeps the penalty
while its measured neighbour escapes in the same pass. Cold doctrine again:
an empty model ⇒ `CachePolicy` scores are `LoadPolicy`'s bit-identically
(and load's all-cold are §7.1's). The `ttft` stat deliberately stays OUT
of the formula — TTFT differences are queue + prefill, both already terms
of T; adding it double-counts. `test_cache_policy` pins the gating
arithmetic; `test_tune_cache` pins the one Router-reachable divergence
end-to-end (spill onto a foreign-held, fully measured fast box: penalized
at `load`, admitted at `cache`).

**Measured tier — `MeasuredPolicy : CachePolicy` (v0.5, M7, decision #39).** The §12
hook, implemented. Routing under uncertainty is a POMDP, and the tier splits it the
tractable way: a **belief** over throughput, and **control** that is still
certainty-equivalent greedy over the load tier's formula — no online RL, no second
scheduler, the MAX law and the tie-break chain verbatim. The reward is expected
end-to-end time-to-last-token: every term already lives in `T(b)` (decode, prefill,
queue), so TTFT stays a *term* of T and decision #37's exclusion of `ttft` as a
standalone factor keeps (adding it double-counts queue + prefill). The belief is
`perf::PerfModel`'s measured submodel (§5.6): a per-backend Kalman posterior over
`ln(solo tps)` — prior `N(ln(speed hint), (ln 2)²)`, random-walk process noise
`(ln 2)²/1800` per second so σ regrows while a box stays silent — fused from two
observation kinds: **O1**, every decoded sample (the same `tps` that feeds the bins,
inverted to solo through the concurrency curve), and **O2**, scoreboard deltas:
vendor `decode_ms` accumulates PER-SLOT seconds, so Δ`output_tokens` ÷ Δ`decode_ms`
is already a per-slot decode rate — attributed to solo through the curve ratio at
llmp's own time-weighted active mean k̄ (which concurrency's ratio to divide by —
and k̄ < 1 means the gauge saw no activity at all, so the sample is DISCARDED,
never guessed), with observation weight proportional to the token mass in the
delta. Placement reads: a HOT bin is still used VERBATIM (every pinned
placement of the lower tiers survives at `measured`); a cold bin swaps the
`speed/k` prior for the posterior mean carried through the curve ratio, and
`warm_factor` keeps the cache tier's priced arithmetic — #41 later added a floor
condition to WHERE that arithmetic counts as priced, not to what it is (floor
paragraph below). Four commitments
shape the tier:

- **Sole-access premise.** llmp is its backends' only client, so every concurrency
  that bends a curve is llmp's own lease history, and O2's k̄ is exact by
  construction. External-tenant terms (effective-k clamps, foreign queue depths in
  scoring) were drafted and RETRACTED before shipping: `live_running`/`live_queued`
  admit late and read stale (measured, §5.3's `live_*` scope note), so they stay
  witnesses on the panel and are never scoring terms. A rate measured under a
  false sole-access premise would be a guess pretending to be a fact.
- **Trust, not sample counts.** `measured_rate` answers only under a precision gate:
  effective observations `n_eff = σ_prior²/σ_post² ≥ 5` AND last observation
  younger than 300 s; the demote gate is a Schmitt band (a trusted estimate holds
  until `n_eff < 3`; an age breach demotes immediately). A backend that never
  clears the gate scores exactly what `--tune=cache` gives it, so **the all-cold
  doctrine survives unamended at `measured`**: no trustworthy observation ⇒ the
  bit-identical §7.1 arithmetic, same ties, same tie-breaks.
- **Anti-exile.** A trusted candidate's score carries an UNCAPPED optimism
  multiplier `exp(0.5·σ_log)` — uncertainty itself bids, UCB-style. Because σ
  regrows with silence, an exiled box's multiplier grows until it wins, samples,
  and its σ collapses: re-probing is structurally guaranteed, not a scheduled
  favor. Hot-bin answers carry no multiplier (their σ is a lie for them — the bin
  IS the truth), so `test_tune_load`-pinned placements hold under `measured`.
- **The curve is a fit LAYER, not a new data source.** The §5.6 bins stay the only
  per-stream ground truth; the submodel fits a piecewise power law `r(k)` in
  log-log space over the HOT bins — knot at the operator's `slots=` (where the box
  runs out of cores: llama.cpp batches share prefill compute and decode bandwidth,
  decision #31's two measured curve classes are its extremes), exponent α₁ below,
  α₂ above, each clamped to [0, 2]. No fit ⇒ ratio `1/k`, the very cold prior the
  tier starts from. Backends carrying the same explicit `class=` pool the shape
  AND the level prior (a class sibling's trusted mean centers a newcomer); a
  matching /props fingerprint (§5.3 `props`) pools the shape only.

**The prefill floor (decision #41).** The tier's prefill term prices two measured
parameters, not one: `prefill_tps` answers the fitted rate of the §5.6 prefill fit
(no ratio fallback at this tier — the caller owns the fallback when the fit is
not there), and the SAME prefill-hot block adds the fitted per-turn floor to the
turn's price: `t_pre = uncached_tok ÷ prefill_tps + prefill_floor` — a hook on
`LoadPolicy::score` defaulting to 0.0, which is what keeps the load|cache freeze
IEEE-exact (`x + 0.0 == x`). A FULL HIT therefore costs the box's floor instead
of ≈ 0: cache lookup, batch admission and the first token run even when not one
token is re-prefilled. And the §7.1 warm penalty is priced away by decision #37's
escape only when the floor is known too — at this tier `arithmetic_covers` is the
cache tier's conditions AND a trustworthy `prefill_floor` answer, on the doctrine
that a half-known term is worse than an unknown one; while the floor is unknown
the penalty stays VERBATIM and the escape does not fire (the spill door of covers
rides the same gate; the cache tier's own answer is untouched — the tightening is
an override, not an edit). What defends a warm conversation then depends on which
side knows its floor, and both phases are pinned in floor units
(`test_measured_policy`'s `warm_rival_must_beat_the_incumbent_by_more_than_a_floor`):
when BOTH candidates' floors are known and equal, the floor CANCELS in the `T`
comparison — the incumbent is defended by exactly the move's re-prefill cost, and
a rival that clears that cost by LESS than one floor still wins, because honest
pricing is honesty, not protection. The defense of one floor is the ASYMMETRY:
while the incumbent's floor is unknown, the charge drops out of its own price
only, and the rival must beat the move cost by MORE than one floor to win — and
must NOT win by less (the test walks both directions, and the phase boundary is
exactly one floor wide: the same rival rate that wins with the incumbent honestly
priced loses while its floor is silently uncharged).

**Probing.** Silence alone re-probes only as fast as optimism can drag traffic to a
stale box, which for a genuinely fast box under a lying hint can be arbitrarily
slow. So at `--tune=measured` the maintenance ticker synthesizes an internal
decode-only completion (`--probe-tokens`, default 32) to each healthy backend that
is IDLE (active == 0) and whose posterior has fallen out of trust, at
`--probe-interval` (default 300 s; `inf` disables). It rides the dedicated
probe connection (the same transaction shape as the `--erase-on-evict` POST —
non-pooled, bounded end-to-end by `--probe-timeout`), never the pipeline: totals,
`usd_priced`, records, and dashboard usage never see it, and the additive
`backends[].probing` ledger (§5.3) is what makes that invisibility itself visible.
WHICH route carries the ask is a fact about the BUILD, so it is discovered rather
than assumed (v0.5.2, decision #39's amendment): the probe walks `/completion` →
`/v1/completions` → `/v1/chat/completions` in the order the ask COSTS (raw prompt,
modern completion surface, then the chat route real traffic already proved — which
costs a templated prefill and one synthetic conversation parked in a slot), latches
the first that answers, and lets only a "no such route" answer (404/405/501) advance
the walk. A box that answers none of them says so once and is left alone: re-asking a
permanent question every interval is not an audit trail, it is noise that buries the
traffic the tier exists to explain. llamacpp §3 holds the rules, including why a
timeout or a 400 ends the attempt instead of moving to the next dialect.
Attribution is honest by construction: solo k=1 is claimed only when the active
pair sampled before and after the transaction both read zero — a request that
arrived mid-probe makes the sample's k unobserved, and it is DISCARDED rather
than guessed. While a probe is in flight the ticker holds that backend's O2 push
(the probe decodes at a k̄ that excludes itself; feeding its tokens through the
aggregate would inflate the estimate).

**Migration.** Compaction-time migration needs NO mechanism: §6.5's re-bind of a
compacted context rides normal scoring, and a measured fleet routes the reopened
session wherever the posterior now says it is fast — pinned by `test_tune_measured`.
Between turns the binding itself is the obstacle, and direct admit (§7.2 bound
branch) is where affinity outranks scoring; it now consults
`SelectionPolicy::migration_target(scored, backends, bound)` under L3 — the default
returns `bound`, so every tier below `measured` is untouched — and `MeasuredPolicy`
vetoes only on a SUSTAINED margin: an alternative must beat the bound box by
`--migrate-margin` (default 1.25) throughout `--migrate-dwell` (default 45 s), and
the session's last move must be older than `--migrate-cooldown` (default 600 s).
A vetoed binding simply admits elsewhere and re-binds like any spill — the binding
follows service, never the other way round. Speculative prefill — replaying a bound
session's context on the prospective target BEFORE the move — is REFUSED: it would
require llmp to retain or resend client prompt content, and the privacy invariant
(§2, §6.4) is not for sale for one turn of TTFT.

**Audit — the tier has to explain itself.** A tier that routes on beliefs the
operator cannot see needs a written record of what it believed and what it did,
so `measured` is also the one tier that narrates itself: the per-decision stamps
and the four `EvTune*` records of §5.4, plus the evidence and fleet ledgers of
§5.6. Three rules hold it together:

- **Selection stays pure.** The baselines are computed in `best_locked` as
  read-only byproducts AFTER the same candidate filter and BEFORE the same
  tie-break chain, never as inputs to it: `price_source` re-walks `tps_for`'s
  branch chain to name `hot|belief|prior` instead of letting `score()` write
  state (core.md §2 purity), and the audit's round-robin cursor advances only on
  a stamped decision, so it is a witness to the rotation and never a participant.
  A tier that could change a decision to explain it would explain nothing.
- **The freeze is the existence rule.** A path that contested nothing stamps no
  contest: a bound-keep admit (affinity held, no veto) carries the kept box's score
  with `keep` set and NO runner-up, no baselines and no divergence, and a tier that
  priced nothing leaves `via == ""`, which serializes to no `tune` object at all.
  Below `measured`,
  `stamp == nullptr`, nothing emits, nothing counts, and every new key is absent —
  so the pinned goldens of the lower tiers are unaffected by the audit's existence,
  priced keeps included.
- **Compare against the naive, not against a rival of your own making.** The
  baselines are the static hint argmax and a round-robin continuation — policies
  an operator could have written in a line. The quote they make is labeled as a
  quote (§5.6), and the two figures that need no belief to be true are published
  beside it: how often the tuner disagreed with the naive policies, and how well
  its own σ matched the error reality delivered.

### 7.2 Queuing (ticket kernel — shared by both llmp variants)

- Every queued request is a **ticket**: `try_acquire` (§5.2) either admits
  immediately (`Lease`) or enqueues a waiter and returns its `TicketId`; the
  ticket's `AdmitFn` is the *only* later outcome channel and fires exactly
  once — `Lease` on admission, `Reject::QueueTimeout` on `expire_ticket`,
  `Reject` on `cancel_ticket` (hangup/shutdown). A **single ticket sequence**
  numbers every waiter across the global FIFO and the per-backend bound FIFOs
  (monotonic under L3; a continuation's re-acquire gets a fresh, *higher*
  number — fairness preserved); FIFO order *within* each queue is ticket
  order, and the head-of-queue check (no barging) is part of the kernel's
  admission predicate.
- **Admission pass:** every wake source — `Lease` release, `on_health`
  transition, ticket join/leave/expire/cancel — runs one pass: admissions and
  cancellations are collected into a local list and their `AdmitFn`s fire
  **after the pass completes and L3 is released** (§4.4; never under L3, no
  re-entrancy into the pass itself).
- **Bound session, backend full:** default (`Wait`) enqueues the ticket on
  that backend's bound FIFO — preserves the cache and avoids double
  re-prefill. **Bound tickets own their backend's releases:** on a slot free
  at X, X's bound-queue head is admitted before any unbound waiter may take
  that slot (affinity intentionally outranks global FIFO *on that backend*;
  unbound waiters are not starved because bound queues only consume their own
  backend's capacity). `Spill` re-runs §7.1 excluding the bound backend; if
  that yields no candidate the ticket **falls back into the global FIFO**
  (unless policy `Reject`). Policy `Reject` → immediate at-enqueue
  `Reject::BoundFull` (→ 429; the third and final legal at-enqueue Reject —
  every other rejection is a ticket outcome). On `expire_ticket`
  (`--queue-timeout`
  elapsed): 429 (body identifies the waiting backend) + `EvQueueTimeout` —
  QueueTimeout is **always** a ticket outcome, never returned by `try_acquire`
  directly.
- **Unbound, no candidates:** single global FIFO; on each pass (any Lease
  release or health change) the head-of-queue unbound tickets re-run §7.1.
  Strict FIFO admission; no priority in v1 (field reserved in the ticket
  record).
- **Client disconnect while queued:** the threaded `acquire()` wrapper
  evaluates its `CancelFn` every ≤ 250 ms slice (§4.4); proxy composes it as
  `stop_requested ∨ Sink::probe_hangup()` (non-blocking `poll()` of the client
  fd, rate-capped ≤ 4/s/waiter) — the wrapper then calls
  `cancel_ticket(id, Shutdown)`, so a hung-up
  queued client releases its ticket promptly instead of holding the FIFO
  until timeout, even with `--queue-timeout inf`.
- **Queued connections never "idle":** while a request is queue-waiting,
  `--client-idle-timeout` is **suspended** (the worker is parked in the
  kernel, not idling on its connection; §8). The only bounds on a queued
  wait are `--queue-timeout`, the hangup probe, and shutdown.
- `--queue-timeout inf`: wait forever; only shutdown, client hangup (probe →
  `cancel_ticket`), or the all-backends-down condition (§7.4, delivered as a
  ticket outcome) release waiters.
- Queue depth is reported in `/stats` (with `queued_oldest_age_s`, §5.3);
  429 carries `Retry-After: 1`.

### 7.3 Failure handling

- Connect/refused/reset **before response head**: release lease, mark backend
  **unhealthy immediately** (`Router::on_health(id, false, err, now)` —
  failure-driven detection, no need to wait for the next poll; `last_error`
  recorded), retry via `acquire` with the attempted backend appended to
  `RouteRequest::exclude` (≤ `--retries` total attempts; `--retries` ≥ 1
  enforced by `validate()`).
- Failure **after head** (mid-stream): close client stream; for SSE the client
  sees a truncated stream (no llmp-invented error event in-band). Recorded
  `upstream_failed`. (Future robust-proxy buffering, §12.)
- **Client disconnect** mid-request: worker notices on write failure, closes
  upstream connection (removes it from the pool), releases lease early, records
  `client_aborted`. Pre-forward (queued) disconnects: §7.2 hangup probe.
- `Client::Error` → behavior: `RecvTimeout`/`RecvEof`-before-head treated like
  connect failure (retry set); `TooManyConns` is an internal assertion-level
  condition (queueing guarantees checkout ≤ slots+1 ≤ max_conns) → logged, 500.
- Backend unhealthy → excluded from candidates; bound waiters on it keep
  waiting until `queue_timeout` (policy `Wait`) — logged loudly.

### 7.4 Backend health state machine

States: **Unknown** (startup, before first probe), **Healthy**, **Unhealthy**.

- **Unknown is not a candidate** — never route into a llama-server that is still
  loading its model (its `/health` answers 503 `"Loading model"` until ready).
  All backends are probed once at startup. `--health-interval 0` disables
  probing entirely → backends start Healthy (trust mode).
- **→ Unhealthy triggers (immediate, no consecutive-failure counter):** health
  probe failure, or a request-path connect failure before response head (§7.3).
- **→ Healthy trigger (only):** a successful `GET /health` 200.
- **While Unhealthy**, probing slows to `--offline-probe-interval` (default
  **60 s**); `--health-interval` (default 15 s) applies to Healthy backends only.
  Recovery therefore takes up to one offline-probe interval — by design, to avoid
  hammering a box that may be wedged or rebooting.
- **On Healthy→Unhealthy transition:** evict all bindings on that backend
  (`AffinityIndex::evict_backend`, reason `BackendDown` — its KV caches died with
  it, affinity would be a lie), clear its `warm_holder` (no penalty for a cold
  server), suppress `BackendDown` erase notices (unreachable), emit
  `EvBackendState` (console WARN line + JSONL + `/stats down_since`).
- **All backends Unhealthy:** new requests → 503 `llmp_no_backends` immediately
  (existing behavior) + one console WARN until the state changes; waiters
  already queued are released with `Reject::NoHealthyBackend` after the all-down
  grace window (core.md §2, health-state notes).
- Recovery rejoin is automatic: next successful probe → Healthy → admitted as a
  candidate again as a cold backend (no warm reservation).

## 8. HTTP Requirements (both sides)

- HTTP/1.1, keep-alive default, `Connection: close` honored; request `Transfer-
  Encoding: chunked` supported; responses streamed with `Transfer-Encoding: chunked`
  (and `text/event-stream` unbuffered, flushed per read).
- **Relay preservation invariant (normative, replaces any "byte-exact framing"
  phrasing):** llmp preserves the **status code, body bytes, and all non-hop-by-
  hop response headers verbatim**; the message *framing* is llmp's own: if the
  proxied response has a `Content-Length`, llmp may replay it with the identical
  body, or re-frame as chunked (both legal; chunk boundaries in a stream are
  llmp's own). Hop-by-hop headers (`Connection`, `Transfer-Encoding`,
  `Keep-Alive`, `Upgrade`) are stripped from the relayed head. Tests assert:
  body bytes equal, status equal, header set equal modulo hop-by-hop +
  `X-LLMP-Backend`.
- **Methods:** `/v1/chat/completions`, `/v1/completions` accept POST only;
  `/v1/models`, `/health`, `/stats` accept GET and HEAD (HEAD = same head, no
  body). Wrong method → 405 with Allow. Server suppresses body writes for HEAD
  on all llmp-generated responses. Unknown/other methods → 405/404 per routing.
- **Routes and credential lanes (v0.3).** The full surface, and which secret (if
  any) each one costs:

  | route | methods | lane | notes |
  |---|---|---|---|
  | `/v1/chat/completions`, `/v1/completions` | POST | **API key** | 401 without one when any key is configured |
  | `/v1/models` | GET, HEAD | **API key** | a `/v1` route, not a stats route: the read token does **not** open it |
  | `/stats` | GET, HEAD | **API key or read token** | open when no key is configured (unchanged since v0.1) |
  | `/stats/stream` | GET | **API key or read token** | SSE; **GET only** — a HEAD stream would discard every frame (the Sink HEAD rule) while still spinning a worker with no backpressure |
  | `/health` | GET, HEAD | public | a liveness probe cannot be asked to hold a secret |
  | `/`, `/ui`, `/ui/app.css`, `/ui/app.js` | GET, HEAD | public | `/` → 302 `/ui`; the page is what goes in a browser URL bar |

  The asymmetry is the design: a monitoring page must never hold the credential
  that can spend GPU time, so the browser's token opens the read lane **only**
  and the API key never reaches the browser at all (the token is minted —
  `util::random_hex(16)` — only when a key exists to keep away from it, logged
  once at Info, and injected into the document as
  `<meta name="llmp-ui-token" content="…">`).

  Presented as `Authorization: Bearer …` **only**, never as a query parameter:
  a token in a URL lands in access logs, proxy logs and browser history. The page
  therefore uses `fetch()` + a hand-rolled SSE reader rather than `EventSource`,
  which cannot send headers; the wire format stays plain SSE so `curl -N` works
  unchanged. Comparison is constant-time (`util::constant_time_equal`).

  The page and its assets are **embedded at build time** (`src/ui/*` →
  `cmake/embed_assets.cmake`, as raw-string literals inside an
  `add_custom_command`, so editing `app.js` rebuilds instead of silently serving a
  configure-time embed). There is no static directory and no path resolution —
  the asset table is an exact-match lookup over three names, so `/ui/../ui/app.js`
  is a 404 the same way `/ui/app.wasm` is: there is nothing to traverse.
  `Content-Security-Policy: default-src 'none'; script-src 'self'; style-src
  'self'; connect-src 'self'; img-src 'self' data:; base-uri 'none';
  form-action 'none'; frame-ancestors 'none'`, plus
  `X-Content-Type-Options: nosniff`, `Referrer-Policy: no-referrer`, and
  `Cache-Control: no-store` on the document (it carries the token); no inline
  script or style anywhere, which is what makes injecting a secret into that
  document safe — an injected string has no way to execute, and `frame-ancestors
  'none'` keeps the page from being dragged into another origin that can reach
  this port.

  **`--no-ui` removes the page and the stream, never the data**: `/`, `/ui`,
  `/ui/app.*` and `/stats/stream` 404, `/stats` is served exactly as before. The
  pretty picture is optional; the debugging surface is not.

- **`/stats/stream` framing (normative).** Response head: `text/event-stream`,
  chunked (a stream has no `Content-Length`), `Cache-Control: no-store`,
  `X-Accel-Buffering: no`. First body bytes announce `retry: 1000`, so a client
  that loses the stream reconnects on the server's cadence. Frame kinds:
  `snapshot` (the whole `GET /stats` document plus `events[]` catch-up, on
  connect, every 10 s, and whenever the ring wrapped under the reader), `event`
  (one `{seq,t,ev,…}` record the moment it lands), `tick` (`?view=core` on
  `--ui-interval`), and `: ping` comments every 5 s so an idle channel still
  proves itself alive and a dead one is noticed. `id:` is the delivery `seq`, so
  `Last-Event-ID` resumes without a gap or a repeat. Over `--ui-max-streams` →
  503 + `Retry-After` (each stream pins a connection worker, so the cap is a real
  resource limit; `/stats` still answers). `--ui-stream-max-age` ages a
  connection out **cleanly**: a farewell comment, then the chunked terminator —
  a reader must be able to tell "the server rotated this connection" from "the
  bytes were lost".
- Limits: header block ≤ 32 KiB → 431; URL+query ≤ 8 KiB → 414; request body ≤
  `--max-body-bytes` (default 64 MiB — multimodal base64 payloads) → 413.
  **Accepted risk (v1):** worst-case concurrent body buffering =
  `--max-clients` × `--max-body-bytes` (≈ 8 GiB virtual at defaults, RSS only
  as actually consumed) — safe at target scale; both flags are the knobs; no
  global in-flight body budget in v1.
  `Expect: 100-continue` → llmp sends `100` only when the request line/headers
  pass validation and a body is expected; if validation fails, the 4xx is sent
  directly (client may still send body — llmp drains or closes per RFC 9110
  §10.1.1); a mid-body 413 closes the connection after responding.
- Server side: thread per connection (capped `--max-clients`; over-cap → 503);
  idle connection timeout `--client-idle-timeout` (default 1 h; agents idle
  between turns; matches llama.cpp 3600 s). **The idle timer measures
  keep-alive silence *between* requests — it is suspended while a request is
  queue-waiting** (§7.2): a worker parked in `acquire()` is not an idle
  connection, and a silent queued client must not be closed under
  `--queue-timeout inf`. HTTP/1.0 clients (no chunked support) get
  `Connection: close` responses with CL framing when possible.
- Client side: pooled keep-alive per backend, max `slots+2` connections per
  backend (queued requests hold no connection while waiting), reap idle >
  `--idle-conn-reap`, TCP_NODELAY, connect timeout `--connect-timeout`
  (default 5 s, DNS included), read timeout: none for SSE (liveness via
  llama.cpp's `--sse-ping-interval` comments), **600 s for non-stream
  REQUESTS only**. Control-plane probes (llamacpp health/models, llamacpp §2)
  do NOT ride the pool or the 600 s budget: they use
  dedicated (non-pooled) connections with the **entire transaction**
  (connect + head + body) bounded by `--probe-timeout` (default 5 s).
- **DNS / addressing:** backend hostnames resolved with `getaddrinfo` at
  connect time (worker/poller threads, never main), result cached 60 s per
  backend; multi-A → first IPv4, else first AAAA; resolution failure →
  `Client::Error::ConnectDns` (treated as connect-failure: unhealthy-mark +
  retry path) with the resolver message in `last_error`. Listen host accepts
  IPv4/IPv6 literals and names (`::` binds dual-stack); `X-Forwarded-For`
  formats IPv6 in brackets.
- `X-Forwarded-For` set toward backends with the client address;
  `X-LLMP-Backend: <name>` response header added when
  `send_backend_header` (`--no-backend-header` opts out).
- **Backend URL grammar:** `http://host[:port][/path-prefix]`; omitted port →
  80; the (optional) path prefix is prepended to the forwarded original path
  (join collapses duplicate `/`), enabling path-routing tunnels; scheme match
  is case-insensitive, `https://` rejected at parse (§ util).
- **fd budget:** at startup compute needed = `max_clients + Σ(slots+2) + 32`;
  query `RLIMIT_NOFILE`, attempt `setrlimit` raise to hard limit; if still
  short, reduce effective `max_clients` and log a WARN; actual value printed in
  the startup banner.

## 9. CLI Surface (complete v1)

```
usage: llmp [options]

All SEC arguments accept fractional seconds: "120", "0.2", "1.5s", "5m", "inf".

Secrets / environment: the API key can come from $LLMP_API_KEY instead of the
command line — a key passed as a flag is visible to any local user via `ps`.
Precedence: defaults < environment < flags (both $LLMP_API_KEY and --api-key
add to the accepted-key set; neither set = open proxy). More options may adopt
the LLMP_<FLAG> environment form later.

Backends (at least one required):
  --backend NAME=URL[,slots=N][,speed=F][,model=M][,class=S]   repeatable
      URL: http://host[:port][/prefix]  (omitted port -> 80; commas inside URLs
      must be %-encoded)
      class=S: measured-tier pooling tag (§7.1) — backends with the same class
      share the fitted concurrency curve, and a class sibling's trusted level
      centers a newcomer's prior; informational at every lower tier
      example: --backend jaguar=http://127.0.0.1:18001,slots=2,speed=2.0

Server:
  --host HOST                     default 127.0.0.1 (IPv6 literal / :: ok)
  --port N                        default 8108
  --max-clients N                 default 128
  --api-key KEY                   DEPRECATED (visible in `ps`); repeatable.
                                  Prefer $LLMP_API_KEY. Neither = open proxy
  --client-idle-timeout SEC       default 3600

Routing / affinity:
  --queue-timeout SEC|inf         default 120
  --bound-full-policy wait|spill|reject     default wait
  --cache-reserve SEC             default 600   (0 disables reservation)
  --session-ttl SEC               default 1800
  --max-bindings N                default 1024
  --prefix-block N                default 1024 bytes
  --warm-penalty F                default 0.25
  --no-warm-penalty
  --retries N                     default 2 total attempts (>= 1)

llama.cpp integration:
  --health-interval SEC           default 15 (poll Healthy backends); 0 disables
  --offline-probe-interval SEC    default 60 (re-probe Unhealthy backends)
  --probe-timeout SEC             default 5 (entire probe transaction)
  --idle-conn-reap SEC            default 120
  --connect-timeout SEC           default 5 (DNS included)
  --erase-on-evict                default off
  --tick-interval SEC             default 1

Limits / logging / status:
  --max-body-bytes N              default 64MiB
  --log-level error|warn|info|debug|trace     default info
  --log-file PATH                 default stderr; append mode; NO rotation
  --log-json                      stderr becomes the JSONL event stream
  --status-interval SEC           default 10; 0 disables
  --no-request-log                suppress per-request "done" console lines
  --no-backend-header             omit X-LLMP-Backend response header

Self-tuning (M6):
  --tune off|observe|speed|load|cache|measured
                                  default off = perf pipeline fully unwired
                                  (routing and /stats identical to v0.1.1);
                                  observe = collect stats, route unchanged;
                                  speed = placement uses measured tps@1 where
                                  hot (falls back to the speed= hint cold);
                                  load = placement predicts completion time
                                  (tps@k_after, prefill of uncached bytes,
                                  queue wait) and scores throughput (§7.1);
                                  cache = load + measured arithmetic replaces
                                  the binary warm penalty where it can price
                                  the stay-warm vs move trade (§7.1);
                                  measured = cache + a Kalman posterior over
                                  each backend's solo rate fills cold bins,
                                  idle-time probing keeps it fresh, and a
                                  sustained margin can move a bound session
                                  (§7.1 measured tier, decision #39)
  --tune-min-samples N            default 20; hot gate: samples in a stat bin
                                  before a measurement outranks its hint
  --tune-half-life SEC            default 600; EWMA half-life of the estimates
  --state-file PATH               persist perf stats across restarts (requires
                                  --tune=observe+); unset = OFF (no file I/O)
  --persist-bindings              also persist affinity bindings in the state
                                  file (requires --state-file); reload is
                                  best-effort — a llama restart voids KV, and
                                  one stale binding only mis-routes one request
  --state-save-interval SEC       default 60 (final write always happens
                                  during shutdown drain); 0 = shutdown only
  --stat-ttl SEC                  default 604800 (7 d); loaded samples older
                                  than this are ignored

Measured tier (M7 — only consulted at --tune=measured):
  --probe-interval SEC            default 300; cadence of the idle-time decode
                                  probes that keep the posterior fresh (§7.1);
                                  inf disables probing entirely (floor 5 — a
                                  probe is a real decode on a real box)
  --probe-tokens N                default 32; decode length of one synthetic
                                  probe (prices the decode phase, stays short —
                                  the probe connection's cap is --probe-timeout)
  --migrate-margin F              default 1.25; sustained score factor an
                                  alternative must show before a BOUND session
                                  is moved off its backend; 0 or <= 1 disables
                                  the migration veto (§7.1 migration note)
  --migrate-dwell SEC             default 45; how long the margin must persist
                                  (per session witness) before the veto fires
  --migrate-cooldown SEC          default 600; minimum gap between two
                                  migrations of the same session

Dashboard (browser status page + JSON/SSE stats):
  --no-ui                         serve no dashboard: /ui and /stats/stream
                                  answer 404. GET /stats exists either way, and
                                  so does --ui-slots polling: it feeds that
                                  document, not just the page
  --ui-token TOKEN                credential for /stats and /stats/stream (a
                                  separate, read-only credential: the API key is
                                  NEVER sent to a browser, and the page cannot
                                  perform any mutation). $LLMP_UI_TOKEN is the
                                  `ps`-invisible form; unset = a random token is
                                  minted at startup and logged once. The page is
                                  handed it automatically, which means anyone who
                                  can reach the listen port can READ stats
                                  (default bind 127.0.0.1; remote use is
                                  ssh-tunnel-only, §2)
  --ui-interval SEC               default 1; stream tick cadence
  --ui-max-streams N              default 4 concurrent streams; each holds one
                                  worker thread (counts against --max-clients)
  --ui-stream-max-age SEC         default 3600; the page reconnects on close, so
                                  a half-open tab cannot hold a thread forever;
                                  inf = never close on age
  --ui-slots                      poll llama-server /slots for the per-slot KV
                                  panel (on by default; needs llama-server run
                                  with slot reporting — one that answers 501 is
                                  asked once, ever, and reported "unsupported")
  --no-ui-slots                   do not poll /slots at all — this, not --no-ui,
                                  is the flag that stops that backend traffic
  --ui-slots-interval SEC         default 2 (own cadence on the health-poller
                                  thread, healthy backends only, each read
                                  bounded by --probe-timeout)
  -h, --help                      show this help
  -V, --version                   show version
```

Decision #41 added NO flag: the prefill fit's two extra gates (§5.6) derive from
`--tune-min-samples` (×2 to fit, ×4 to charge the floor; an explicit `Config`
value outranks the ladder), and the fit is wired only at `--tune=measured` — an
operator moving the sample gate moves the fit's gates with it. The
`--prefill-min-tokens` gate and the operator-set floor constant the pre-work plan
listed as options B and C were both REJECTED on the measurement (perf.md §3: a
gate learns from the floor-contaminated population it exists to escape, and no
single constant is right for boxes whose floors differ by 3×), so nothing in this
block changed and nothing new appears in `--help`.

Exit codes: 0 clean shutdown; 2 usage/config error; 3 listen failure.
Runtime aborts/crashes terminate by signal (OS-default codes; no custom crash
handling in v1 — ASan/UBSan builds are the debugging instrument). SIGINT/TERM →
graceful drain (stop accept, 503 queued waiters, wait in-flight ≤ 30 s).

### 9.1 Environment configuration

Config sources are layered **defaults < environment < flags**: a value supplied
on the command line is never overwritten by the environment, and the
environment wins over compiled defaults. Environment variables use the
`LLMP_<UPPER_SNAKE>` form mirroring the flag name.

| Env var | Equivalent | Notes |
|---|---|---|
| `LLMP_API_KEY` | `--api-key` (deprecated) | Single Bearer key. Set-but-empty behaves as unset. Additive: `LLMP_API_KEY` **and** any `--api-key` flags together form the accepted set; only an empty set means an open proxy. |
| `LLMP_UI_TOKEN` | `--ui-token` | The dashboard **read** credential (§8 lanes). Same set-but-empty rule, same `ps` rationale. Unset *and* a key configured ⇒ llmp mints a random one and prints it once, so this variable is how an operator pins the value instead of reading a log line. Unset *and* no key ⇒ no token at all: the read lane is already open, and printing a secret nobody needs is its own exposure. |

`LLMP_API_KEY` exists so the key need not appear in `argv`: anything in
`argv` is world-readable via `/proc/<pid>/cmdline` (`ps`), whereas the process
environment (`/proc/<pid>/environ`, `0400`) is readable only by the same UID or
root — strictly stronger. It is **not** a security boundary (§2); remote use
remains SSH-tunnel-only. The key is read once at startup in `parse_args`, the
sole writer of `Options`.

Environment sources are **only** the two secrets above (no upstream/backend key
is sent in v1 — proxy §2 step 7). All other settings stay on the command line
(or the reserved `--config-file` hook point, §5.1). Deployments pass those via
`ExecStart`; systemd should inject the secrets through `EnvironmentFile=` (a
`0600 root:root` file), never an inline `Environment=` (the unit file is
world-readable).

## 10. Module Decomposition

Build order and per-module specs (each independently developable once 00-infra and
the headers it depends on are frozen):

| # | Module | Depends on | Spec |
|---|---|---|---|
| 0 | infra (cmake/testkit/repo) | — | modules/00-infra.md |
| 1 | `util` | — | modules/util.md |
| 1 | `json` | — | modules/json.md |
| 1 | `status` | util, json | modules/status.md |
| 2 | `http` | util | modules/http.md |
| 2 | `core` | util, json, status | modules/core.md |
| 3 | `llamacpp` | util, http, core, status | modules/llamacpp.md |
| 3 | `proxy` | util, json, http, core, status, llamacpp | modules/proxy.md |
| 4 | `app` + `mockllama` + integration | all | modules/app-integration.md |

`core` depends on `json` only for `/stats` rendering helpers and digest input
helpers kept adjacent; its logic stays I/O-free and clock-injected. `status` is a
leaf-ish infrastructure module (event bus + views, §5.4): `core`/`proxy` depend on
it for the `StatusSink`/event types only — `status` never calls into them.

The **dashboard** (v0.3) does not add a module. Its server half is one component
of `proxy` (`src/proxy/src/ui.cpp` + `include/llmp/proxy/ui.hpp`): route
classification, the two credential lanes, the embedded-asset responder, and the
SSE stream loop. The page itself (`src/ui/dashboard.html`, `app.css`, `app.js` —
no framework, no build step, no third-party script) is turned into C++ string
literals by `cmake/embed_assets.cmake`, a build step of `llmp_proxy` rather than
a module: the deliverable stays one binary, so the assets are compiled in and
there is no directory on disk to serve, traverse, or accidentally leave
world-readable. `proxy` gains no new dependency for it (`util::random_hex` for
the mint, `json` for documents, `http::Sink` for frames).

## 11. Milestones

- **M0 (infra):** repo init, CMake + presets, testkit, CI script (clang+gcc),
  directory skeleton, all public headers frozen as compilable stubs. Everything
  downstream builds green from day one.
- **M1:** `util` + `json` (parallel agents); `status` may start immediately after
  their headers freeze (depends only on util/json). Gate: unit tests green on
  clang & gcc.
- **M2:** `http` (largest risk). Gate: loopback echo/stream tests; soak smoke.
- **M3:** `core`. Gate: unit tests incl. full motivating-example scenario with a
  fake clock. Can start in parallel with M2 (no http dependency); console output
  is validated from M4 integration on (status module already done by then).
- **M4:** `llamacpp` + `proxy` + `mockllama` (parallel). Gate: integration scenario
  tests against mockllama topology.
- **M5:** `app` wiring, `/stats`, docs, real-llama.cpp topology scripts (Qwen3-4B /
  llama3.2-3B class models: two `-np 1` + one `-np 2` instances reproducing
  jaguar/taddy — GGUFs pre-downloaded during M0, ~6 GB total on the 64 GB dev
  box), manual acceptance with OpenCode, and a non-gating `test_smoke_bench`
  (loopback overhead + passthrough numbers recorded for v2 headroom tracking).
  **llama.cpp reference pin:** the tested tag/commit is recorded in
  `docs/spec/llama-ref.txt`; refresh periodically — the control-plane API is
  stable, so a refresh is "re-run the adapter fixtures against the new ref".

## 12. Future-Proofing Hooks (no v1 implementation)

- **Multi-model:** `RouteRequest.model` and `BackendOpt.model` already exist; add
  `Backend.loaded_models` + model-aware `SelectionPolicy` later. llama.cpp now has
  its own router server (`--models-dir`); interop TBD.
- **Measured routing:** IMPLEMENTED in v0.5 as `MeasuredPolicy : CachePolicy` — the
  measured tier of §7.1 with `perf`'s Kalman posterior (§5.6), idle-time probing,
  and the `migration_target` seam (§7.1 migration note, decision #39). The one idea
  this hook once implied and the implementation REFUSED is speculative prefill —
  replaying a session's context on a prospective migration target: it needs llmp to
  retain or resend client prompt content, which the privacy invariant (§2) forbids.
- **Robust transport:** buffer-and-resume needs a sidecar proxy on the client host;
  `proxy` module's relay boundary (byte sink) is the insertion point.
- **ssh tunnels:** subprocess supervisor owning `ssh -N -L` per backend; treat
  tunnels as a `Backend` URL source with health gating — registry needs no change.
- **Config file:** `--config` loader populating `Options` from our own `json`.
- **Status bar:** a menu-bar app remains unimplemented and needs nothing new:
  it tails the `--log-json` JSONL event stream and polls `/stats` — the event
  schema (§5.4, one field mapping for both envelopes) is the contract, and no
  core/proxy change is required. The in-process consumer already exists: the
  dashboard (§8) reads the same document.
- **Admin / mutations:** the dashboard is a *reader*, and the design keeps it
  that way without forbidding the alternative. `/stats` publishes
  `capabilities[]` — the list of mutations this build accepts, **empty in v0.3**
  — so a future page discovers what it may offer instead of assuming a version
  implies an endpoint. The lanes are already separated along exactly the axis a
  mutation needs: the browser holds a read token that cannot spend inference, and
  anything that changes state would join the API-key lane (or a third lane with
  its own token), never the read lane. The stream's wire format is plain SSE and
  the document is already versioned (`schema`), so a mutation surface is additive
  to both: new capability names, new POST routes, no change to what a reader
  sees. What must NOT happen is widening the read lane "temporarily" — the
  property that makes putting llmp in a browser URL bar safe is that the
  credential the page holds can only ever read.

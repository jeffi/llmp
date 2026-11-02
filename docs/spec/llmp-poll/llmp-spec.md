# llmp-poll Master Specification (delta spec)

Status: draft for review. Version 0.1 (2026-11-01). Companion to
[../llmp/llmp-spec.md](../llmp/llmp-spec.md) (v0.1, 2026-10-31), referred to
throughout as **[orig]**.

## 1. Purpose and inheritance

This document specifies the **poll variant** of llmp: same product, same
behavior, reactor concurrency instead of thread-per-connection. Sections of
[orig] not amended here apply verbatim. Explicitly inherited without change:

| [orig] section | Status |
|---|---|
| §1 Purpose, §2 Non-Goals, §3 Supported Behavior Summary | unchanged (thread count in none of them) |
| §5.1 `util::Options` | **extended** — new fields §5 below; existing fields unchanged |
| §5.2 core domain types | **shared ticket kernel** — `TicketId`/`AdmitFn`/`try_acquire(req, timeout, done)`/`cancel_ticket(id, why)`/`expire_ticket(id)` are the SAME surface as [orig §5.2]; threaded-only additions (`acquire()` in `router_wait.cpp`, `CancelFn`) are not compiled by the poll build (core.md §3) |
| §5.3 stats model | unchanged — the pinned `/stats` field list is a **shared golden across variants** incl. per-backend `oldest_lease_age_s` and totals `queued_oldest_age_s`; NO poll-only fields (no `bp_pauses`; water-mark telemetry is `EvAlert{bp_stall}` + debug log — status.md §3) |
| §5.4 status event model | **shared event structs, byte-for-byte** (`StatusEvent`, `StatusSink`, every event struct) — this is the dashboard contract. The `EvAlert` **code list is the shared enum** of [orig §5.4]: this variant produces the shared codes **plus** the poll-only producers `loop_stall`, `loop_exception`, `bp_stall` (additive code strings, no new structs) |
| §5.5 communication matrix | **rows amended per §7**; unamended rows identical |
| §6 prefix affinity (6.1–6.5) | unchanged — canonicalization, checkpoint chain, binding lifecycle, header override, compaction |
| §7.1 scoring + motivating trace, §7.2 queueing rules, §7.3 failure handling, §7.4 health state machine | unchanged as **rules**; only the *mechanics of waiting* change (§6, core.md). The 8-step motivating trace and `test_router_motivating` run as part of the **shared ticket-kernel suite** — unchanged in both variants (fake clock) |
| §8 HTTP requirements (framing invariant, methods, limits, DNS policy values, headers, URL grammar) | unchanged; enforcement moves into state machines (modules/http.md). §8's fd-budget formula is updated by app-integration §4. §8's **queued-idle suspension rule** is implemented as "queued conns get no idle timer" (http.md §3.2); control probes keep §8's dedicated non-pooled `--probe-timeout` transaction (llamacpp.md §1) |
| §9 CLI + exit codes | extended with the flags in §11; every existing flag keeps its name, default and semantics |
| §10 module decomposition | unchanged graph; `http` gains the reactor, `proxy` becomes the request state machine |
| §11 milestones | amended per §12 |
| §12 future-proofing hooks | unchanged; plus timer-wheel and compute-pool swap points noted in README decisions 5, 12 |

## 2. What changes, in one paragraph

The single process keeps its module graph, but all I/O moves onto **one reactor
loop thread** (the main thread): non-blocking sockets registered with
epoll(ET)/kqueue(EV_CLEAR)/`poll(2)`, a binary min-heap timer facility
replacing every blocking wait, explicit bounded buffers with water marks
replacing implicit flow control, and continuations replacing blocked callers.
`core` loses its mutex (its data becomes loop-owned); `http::Server` loses its
worker pool; `proxy::Pipeline` becomes an explicit request state machine; the
health poller and maintenance ticker become loop timers; DNS gets one worker
thread because `getaddrinfo` on the loop is prohibited; the status view keeps
its own thread because stderr can block. Net thread count: **3** (§14). Net
lock count: **2 surviving + 1 new leaf** (§15).

## 3. Architecture

### 3.1 Layering (delta to [orig §4.1])

```
             client (agent)
                  │  HTTP/1.1 (plaintext, keep-alive)
        ┌─────────▼──────────┐
        │        http        │  Reactor (epoll-ET | kqueue | poll) — non-blocking
        │  reactor + conns   │  Server SM · async Client + pool · codecs (shared)
        ├────────────────────┤
        │       proxy        │  Request state machine (routes, auth, digest,
        │                    │  queue tickets, relay, retry)   ← thin
        ├────────┬───────────┤
        │  core  │ llamacpp  │  core: decisions (pure, loop-owned, lock-free)
        ├────────┴───────────┤  llamacpp: async probe/erase ops on the loop
        │ status json util   │  infrastructure (view thread + resolver thread
        └────────────────────┘   are the only non-loop threads)
```

Same rules as [orig §4.1] plus two new ones:

- **No-handler-ever-blocks rule (normative):** every callback entered by the
  reactor (fd event, timer, posted fn) must return in bounded time without
  blocking syscalls (`read`/`write` on non-blocking fds returning `EAGAIN` is
  not blocking; `getaddrinfo`, condvar waits, sleeps, and stderr writes are).
  Review checklist: any new callback is audited for this.
- **Loop-ownership rule:** all cross-module mutable state (backend registry,
  affinity index, queues, connection tables, pools, model registry, evict
  queue, DNS cache) is owned by the loop thread and needs no lock in release
  builds; debug builds assert affinity (§4.4-C, core.md §2).

### 3.2 Processes and threads (delta to [orig §4.2])

Single process. Threads:

| Thread | Count | Role |
|---|---|---|
| loop (main) | 1 | `Reactor::run()` — accept, read-parse, body accumulate, routing, ticketing, connect, relay, flush, timers (tick, health cadence, reaper, TTL sweeps), `/stats` render |
| status view | 1 | unchanged from [orig §4.2]: console status lines + JSONL on its own thread; blocking stderr never touches the loop |
| DNS resolver | 1 | `getaddrinfo` jobs only; results handed back via `Reactor::post()` (C22, http.md §5.6) |

There is **no accept thread, no connection workers, no maintenance ticker, and
no health-poller thread**: each was folded into loop callbacks/timers. Full
justifications and rejected alternatives: §14.

### 3.3 Request lifecycle (delta to [orig §4.3])

Steps 1–9 of [orig §4.3] are the same operations, sequenced by the proxy
request state machine (proxy.md §3) instead of by a blocked worker's
statement order:

```
1  read head+body (http Server SM, loop)          — no thread; buffers bounded
2  path route; auth check                          — Inspecting state (sync)
3  parse JSON → PromptDigest                       — sync on loop (README dec. 12)
4  resolve SessionKey                              — sync
5  Router::try_acquire(req, queue_timeout, done)   — NO blocking; returns
   → Lease | TicketId | Reject                     Lease | TicketId | Reject;
   [timer: expire_ticket at timeout; event: any client-Conn close (EOF/HUP/
    llmp-initiated) → cancel_ticket — proxy §3.5]  admission is event-driven
6  AffinityIndex::index + add_ref                  — sync, loop-owned
7  Client::post_stream (async): DNS → connect →    — UpstreamConnecting/Writing/
   write request → head                            RelayingHead states
8  relay: chunk decode → client write buffer;      — RelayingBody/Flushing;
   water marks pause/resume upstream read          SseObserver shared
9  complete: drop_ref, EvRequestDone, Lease dtor   — sync; keeps keep-alive
   (retry: error before head → release, exclude, re-enter Queued — proxy §3.4)
```

Relay-preservation invariant [orig §8] is unchanged and enforced by shared
codec code (http.md §1).

## 4. Concurrency contract (normative — analog of [orig §4.4])

Every thread, lock, wake path, and blocking prohibition is enumerated here.
**A patch that adds a thread, a lock, or a blocking call must amend this
section first** (review checklist item, same discipline as the original).

### 4.4-C.1 Thread inventory & shutdown join order

| # | Thread | Owned/started by | Shutdown |
|---|---|---|---|
| T1 | main → reactor loop | `app` | exits `run()` itself after the drain machine (§ app-integration §2) completes; last event looped is the `Shutdown` notice handoff to T3 |
| T2 | DNS resolver | `http::Resolver` | joined **1st** after the loop exits; pending jobs abandoned (results posted to a dead loop are dropped by the handoff queue's closed flag) |
| T3 | status views | `status::ViewThread` | joined **last** — logs its own retirement, as in the original |

All threads owned and joinable; `detach()` prohibited. The accept→workers→
ticker→poller join order of [orig §4.4] collapses: those threads no longer
exist. Shutdown sequence: signal → self-pipe event → loop sets `stop` → stop
accept + `Reject::Shutdown` to all tickets + drain (the fixed 30 s grace,
unchanged from [orig §9]) → loop returns → join T2 → stop+join T3 → exit code
([orig §9]: 0/2/3).

### 4.4-C.2 Lock inventory (delta; full table in §15)

| # | Lock | Status in poll variant |
|---|---|---|
| L1 `Server::conns_mtx_` | **vanishes** — connection table is loop-private |
| L2 `Client::pool_mtx_` | **vanishes** — pools are loop-private |
| L3 core lock | **vanishes in release**; becomes `LLMP_ON_LOOP` affinity assert in debug (core.md §2) |
| L4 `StatusModel::mtx_` | **survives** (loop emits, view thread reads) |
| L5 `util` logger | **survives** (loop, view, resolver, signal-adjacent code) |
| L6 EvictSink queue | **vanishes** — queue is a loop-owned deque; cap-256/drop-oldest/`EvAlert` semantics preserved as behavior (llamacpp.md §3) |
| L7 `ModelRegistry` | **vanishes** — written and read only by the loop |
| **R1 (new)** reactor handoff queue `mtx_` + wake | **leaf**; protects the `post()` FIFO + wake fd; held across nothing but enqueue/dequeue; wakes the loop via eventfd (Linux) / self-pipe (BSD/macOS) |

Nesting: R1 and L4 are leaves; L5 is a leaf; nothing nests. The [orig]
L3→L4/L6 orders become trivially satisfied (no L3). `StatusModel`
gauge-pull-before-L4 rule [orig §4.4] is superseded: gauges are **pushed** by
the loop (status.md §3), so `snapshot()` calls no foreign code while holding
anything.

### 4.4-C.3 Wait/wake protocol (delta)

There are **zero condition variables** in the poll variant. Every wait of the
original becomes data + events:

| Original wait | Poll replacement |
|---|---|
| core queue condvar, 250 ms slices, `CancelFn` probe | `TicketId` in FIFO + queue-timeout `TimerHandle` (`expire_ticket`) + immediate EOF/HUP event **or any llmp-initiated conn close** on the client fd → `Router::cancel_ticket` (core.md §3, proxy.md §3.5). The 250 ms slice machinery disappears entirely; hangup detection is event-driven (strictly faster, §16-B3) |
| accept blocking | reactor In-interest on listen fd, accept drained to `EAGAIN` |
| connect `poll()` | non-blocking `connect()` + Out-interest + `SO_ERROR` + connect timer (http.md §5.2) |
| recv/send blocking loops | In/Out-interest + bounded buffers (http.md §3–5) |
| per-conn idle `poll` timeout | per-conn idle `TimerHandle`, reset on every byte — **SUSPENDED while the conn's request is queue-waiting** (a queued conn gets NO idle timer; [orig §7.2/§8] suspension rule taken literally; http.md §3.2) |
| ticker `sleep(--tick-interval)` | loop timer, re-armed each fire |
| view thread condvar tick | **unchanged** — T3 is a real thread and keeps its timed wait |

Wake sources that previously `notify_all` (lease release, `on_health`,
queue join/leave, shutdown) now synchronously run the admission predicate for
the affected queues inside `release()` / `on_health()` / ticket ops and invoke
admission continuations (core.md §3). FIFO fairness, head-of-queue
no-barging, and the single ticket sequence are unchanged logic.

### 4.4-C.4 Atomics (whitelist — no others permitted)

- `util::stop_requested` — unchanged: async-signal handler stores + single
  `write()` to the self-pipe; the self-pipe is a reactor fd in this variant
  (app-integration §3).
- `Reactor` internals: the handoff-queue `closed` flag (guarded by R1 for all
  uses that matter; atomically readable at loop exit) and the iteration-time
  metric `last_iter_us` (writer: loop; reader: none off-loop in v1 — kept
  atomic for the stall test's debug hook only).
- Per-request cancel flags **disappear** — cancellation is same-thread state
  on the request machine (proxy.md §5); nothing crosses a thread boundary.

### 4.4-C.5 Data-race hygiene

- Everything loop-owned is simply *not shared*: no snapshot-before-lock rules
  needed for reads from loop code (registry, bindings, queue depths may be
  read directly by `/stats` rendering on the loop).
- The **view thread** may read *only* `StatusModel` state under L4 (pushed
  values). It must never call into http/core/llamacpp; the gauge-push rule
  (status.md §3) is what guarantees this. Regression test retained.
- The **resolver thread** touches only its job deque (under R1) and libc
  resolver state; it never sees fds or core state.
- `StatusModel::emit()` remains non-blocking; rendering only on T3.

### 4.4-C.6 Verification

- **TSan** preset retained but scoped (README dec. 15): `status`
  model/view tests, `reactor::test_post_from_thread`,
  `test_shutdown` integration, `test_concurrency_sweep`. The shared
  ticket-kernel suite is single-threaded (fake clock) and needs no TSan in
  this build; the threaded build runs its own wrapper/threading suites
  (core.md §5) — blocking-wrapper and transport tests are threaded-only.
  ASan/UBSan unchanged.
- **Loop-assert mode** (debug builds): `LLMP_ON_LOOP(reactor)` aborts with a
  diagnostic if loop-owned state is touched off-loop, if a reactor callback
  exceeds a built-in 5 s hard bound (watchdog inside the loop measuring its own
  iteration before/after each callback — catches accidental blocking in
  debug), and if stale-generation handles are *used* rather than dropped.
  Replaces `DEBUG_LOCK_ORDER` held-set instrumentation for the vanished
  locks; retained unchanged for L4/R1 leaf discipline.
- The `test_snapshot_vs_emit_deadlock` test [orig status §5] runs unchanged
  (2 threads: hammer emit + snapshot, no gauge provider under L4 since
  pushes replaced pulls).

## 5. Data model deltas ([orig §5.1] extended)

`util::Options` additions (every one has a default and a CLI flag, §11):

```cpp
// util/options.hpp — appended fields (existing fields untouched)
enum class IoModel { Auto, Epoll, Kqueue, Poll };   // README dec. 3

struct Options {
  // ... all [orig §5.1] fields, unchanged names/defaults ...
  IoModel  io_model        = IoModel::Auto;
  size_t   relay_buf_high  = 1ull << 20;    // per-conn per-direction high water
  size_t   relay_buf_low   = 256ull << 10;  // resume mark; must be < high
  util::Duration loop_stall_warn = 250ms;   // 0 disables EvAlert{loop_stall}
};
// validate() additions: relay_buf_low > 0 && relay_buf_low < relay_buf_high;
// io_model explicit-but-unsupported-on-platform → error string; io_model
// "threaded" is not a value in this build (help text points at the llmp
// threaded variant).
```

New cross-module types (defined in http/core; sketches normative, module
headers win per the [orig §5.2] authoritativeness rule):

```cpp
// <llmp/http/reactor.hpp>
struct EventHandle { uint32_t slot = 0; uint64_t gen = 0; };   // gen = reuse
                                       // counter (http.md §2.7 — mandatory)
struct TimerHandle { uint32_t slot = 0; uint32_t gen = 0; };

// <llmp/core/router.hpp> — the SHARED ticket-first kernel surface, identical
// to [orig §5.2 / ../llmp/modules/core.md §1]; the poll build compiles the
// kernel and does NOT compile the threaded-only `acquire()` wrapper
// (router_wait.cpp) or CancelFn:
using TicketId = uint64_t;          // == the [orig §7.2] ticket number
                                    // (single sequence preserved; the old
                                    // `struct Ticket { uint64_t id; }` is
                                    // retired in favor of the shared alias)
// AdmitFn fires EXACTLY ONCE per ticket, on the loop thread, with the final
// outcome. Per the SHARED admission-pass law ([orig §4.4] "AdmitFn never runs
// under L3" — the kernel's lock-free analog here): during a pass the kernel
// collects outcomes into a local list; callbacks fire AFTER the pass completes
// and the kernel is no longer mid-operation. In this variant every firing is
// delivered via `Reactor::post()` — the kernel never re-enters the caller
// (core.md §2). Only an immediate `try_acquire` `Lease` return bypasses
// AdmitFn; every queued ticket's outcome — admit, QueueTimeout via
// expire_ticket, or cancel via cancel_ticket — arrives through it, once.
using AdmitFn =
    std::function<void (std::variant<Lease, Reject>)>;

// <llmp/proxy/request_sm.hpp> — state count is NORMATIVE: 13 (proxy.md §3.3
// table, tests, and this enum must agree; "14 states" text is a defect).
enum class St { Accepted, HeadReading, BodyReading, Inspecting, Queued,
                DnsResolving, UpstreamConnecting, UpstreamWriting,
                RelayingHead, RelayingBody, Flushing, Completing, Done };
// HeadReading/BodyReading are owned by http::Server and shown for the
// end-to-end view; the proxy machine starts at Inspecting (proxy.md §3).
// `Flushing` is the FINAL post-finish() flush ONLY. Backpressure parking is
// NOT a state: it is the explicit `bp_parked` sub-flag of `RelayingBody`
// (upstream In-interest dropped, no state change) — proxy.md §3.3 resolves
// the diagram's historical `RelayingBody ⇄ Flushing` ambiguity this way.

// <llmp/status/model.hpp> — gauge push (status.md §3)
struct Gauges { int clients_active = 0, queue_depth = 0, bindings = 0,
                in_flight = 0;
                struct PerBackend { int active = 0, queued = 0;
                  util::TimePoint down_since{}; double oldest_lease_age_s = 0; };
                std::vector<std::pair<uint32_t /*BackendId*/, PerBackend>> live;
                std::vector<std::pair<uint32_t /*BackendId; plain int —
                status must not depend on core*/, uint64_t>> erase_counts; };
```

`PromptDigest`, `SessionKey`, `Binding`, `RouteRequest` (minus nothing —
`exclude` stays), `Reject`, `Lease`, `EvictNotice`, `RequestRecord`, and the
full `StatusEvent` variant are **unchanged** [orig §5.2–§5.4]. `CancelFn` and
the blocking `acquire()` [orig §5.2] are **threaded-build-only** (they live in
`router_wait.cpp`, which the poll build never compiles; [../llmp/modules/core.md
§1]); here their job is done by `cancel_ticket(TicketId, why)` fired from loop
events (core.md §3) — and by the close⇒ticket-cancel invariant (proxy.md §3.5).

## 6. Where the blocking constructs went (summary; ledger in §13)

`acquire` blocking wait → `TicketId` + pass-collected `AdmitFn` (post-
delivered, core.md §2); connect → reactor Out-interest;
SSE read → In-interest + decoder SM; client write → Out-interest + bounded
buffer + water marks; DNS → resolver thread + post; sleep/poll-timeout
timers → min-heap timers; shutdown drain → loop drain machine + drain timer;
console write → unchanged (view thread).

## 7. Communication-matrix deltas ([orig §5.5] — only changed rows restated)

Unamended rows (C2, C5, C7, C7b, C8, C9, C11 payload rules, C12, C14, C17
output contract, C19, C20) are unchanged, *including all event payloads and
emission responsibilities*; only their Locks column changes wherever L1/L2/L3/
L6/L7 vanish. Changed/added rows:

| # | Producer → Consumer | API / channel (poll) | Payload | Trigger | Locks |
|---|---|---|---|---|---|
| C1 | reactor → server SM | `Reactor` fd event → `Server::on_conn_event(EventHandle, Ev)` | fd readiness | socket readable/writable | none (loop) |
| C1b | server → proxy SM | `Handler(shared_ptr<RequestCtx>, Sink&)` — **returns immediately**; sink enqueues bytes; `Sink::set_observer(hangup_cb)` forwards client EOF/HUP to the machine | parsed head+body + async sink | request fully read | none (loop) |
| C3 | proxy → core | `Router::try_acquire(RouteRequest{exclude}, timeout, done)` → `Lease｜TicketId｜Reject` (immediate `Reject` only for NoHealthyBackend/Shutdown/BoundFull at enqueue — `BoundFull` = policy `reject` (§7.2), maps to 429; `QueueTimeout` is ALWAYS a ticket outcome via `expire_ticket`); `cancel_ticket(TicketId, why)` (idempotent, first resolver wins), `expire_ticket(TicketId)`, `release` — shared kernel signatures per [orig §5.2] | session, digest, model, excludes | per request + each retry re-entry | none (was L3) |
| C4 | proxy → core | `Lease` (RAII) — destructor **must run on the loop** (debug assert); its admission pass **collects** outcomes and the resulting `AdmitFn`s fire after the pass completes, delivered via `post()` — never synchronously inside the dtor (core.md §2) | placement decision; release | admit / request end / abort | none |
| C6 | proxy → http | `Client::post_stream(path, headers, body, on_head, on_chunk, on_done) → OpId`; `client.cancel(OpId)`; `client.pause_read(op)`/`resume_read(op)` | raw bytes out; head + chunks back | per forward/attempt | none (pool loop-owned) |
| C10 | core → proxy | `EvictSink` = plain non-blocking `std::function` called on the loop; app's bounded deque (cap 256, drop-oldest + `EvAlert{evict_queue_overflow}`) is a loop-owned list; drained by the loop tick (was T3) | {session, backend, reason} | `sweep()` TTL/LRU and `evict_backend()` | none (was L3→L6) |
| C13 | loop timer → llamacpp | `Adapter::probe_health_async(cb)`, `refresh_models_async(cb)` (fire-once callbacks; ≤1 in-flight per backend) | health bool+err; model ids | dual cadence (llamacpp.md §2) | none |
| C18 | loop → status | **push** `StatusModel::update_gauges(Gauges)` on every state-changing transition (accept, admit, release, queue join/leave, health change, erase) and every tick | numeric gauges | as listed | L4 (short hold) |
| C21 | signal → loop | `util::stop_requested` + self-pipe fd **registered as a reactor fd**; handler body = store + `write()` (async-signal-safe) | shutdown | SIGINT/TERM | atomics whitelist |
| **C22 (new)** | resolver → loop | `Reactor::post(fn)` with the `getaddrinfo` result (or error); coalesced per host while a job is in flight | addr list / gai error | job completion | **R1** |
| **C23 (new)** | (any thread) → loop | `Reactor::post(fn)` general handoff (v1 users: resolver only; signal uses the self-pipe, not post — post is not async-signal-safe) | closure | as needed | **R1** |

## 8. HTTP behavioral preservation

[orig §8] remains normative end to end: HTTP/1.1 + keep-alive, the
relay-preservation invariant (status, body bytes, non-hop-by-hop headers
verbatim; framing is llmp's own), methods/405/414/431/413 limits,
`Expect: 100-continue` handling, `Connection: close`, HTTP/1.0 peers get
CL-or-close, `X-Forwarded-For`, `X-LLMP-Backend` (+ `--no-backend-header`),
backend URL grammar, timeouts (`--client-idle-timeout` 3600 s keep-alive idle
— implemented as a per-connection last-byte timer, **suspended while a request
is queue-waiting: queued conns get no idle timer at all**, http.md §3.2 —
matching [orig §7.2/§8]'s suspension rule; `--connect-timeout` 5 s
**including** the DNS phase; no stream read timeout, liveness via llama.cpp
`: ping`; 600 s non-stream **REQUEST** read — request path only), control-
plane probes keep [orig §8]'s dedicated non-pooled connection with the entire
transaction bounded by `--probe-timeout` (default 5 s; llamacpp.md §1 — NOT
the 600 s request budget), DNS cache 60 s / IPv4-first-on-multi-A /
`ConnectDns` error path. What changes is only *how* each is enforced:
state machines and timers in modules/http.md instead of blocked threads. The
idle timer semantics are pinned to the original's **stated** behavior (per
the convergence batch, [../llmp README #17d]): any received byte re-arms it;
it bounds silence, not request duration; and it does not run while a
connection's request is parked in the queue.

## 9. Milestone-relevant module graph

[orig §10] graph unchanged. Implementation-order note: `http` splits into two
deliverables — (M2a) shared pure layer: message/framing codec (the shared
`framing.hpp`)/SSE observer (identical files to the threaded variant), and
(M2b) reactor + server/client state machines on top. M3 (`core`) can and
should start at M0 end since its logic is unchanged and the shared
ticket-kernel suite runs unchanged in this build (core.md §5).

## 10. Testing doctrine (delta)

Acceptance tests are still written BEFORE implementation, per module. New
rule: **every poll-variant state machine must have a FakeReactor test that
drives every legal transition of the normative table (proxy.md §3.3) and
every cancellation edge** (proxy.md §6, http.md §7) before any loopback test
is accepted. Reuse is claimed only in the SHARED-SUITE form (identical
wording on both sides): **the shared ticket-kernel suite runs unchanged in
both variants (fake clock); blocking-wrapper and transport tests are
threaded-only; scenario/integration suite is a BEHAVIORAL contract run
against either binary** (core.md §5, app-integration §5,
[../llmp/modules/00-infra.md §1.1]). That behavioral contract — subprocess
CLI + wire assertions, per-variant driver shim — is the primary proof of
behavioral identity.

## 11. CLI surface delta ([orig §9] extended; everything else identical)

```
New flags (same conventions: SEC accepts fractional seconds; feed util::Options):

  --io-model auto|epoll|kqueue|poll   default auto (epoll on Linux, kqueue on
                          macOS/BSD). Forces the reactor backend; `poll` runs
                          the portable fallback (CI matrix). Unknown-to-platform
                          → usage error exit 2. There is no `threaded` value in
                          this build; `--help` prints "this binary is the
                          reactor (poll) variant".

  --relay-buf-high BYTES  default 1MiB. Per-connection, per-direction write
                          buffer high-water mark (http.md §4). Over it: pause
                          the peer's read interest (backpressure), never drop
                          or fail.

  --relay-buf-low  BYTES  default 256KiB. Low-water mark; resume reading at
                          (low − bytes already drained since). Must satisfy
                          0 < low < high (validate()).

  --loop-stall-warn SEC   default 0.25. If one loop iteration's callback work
                          exceeds this, emit EvAlert{loop_stall} (rate-limited
                          to 1 per --status-interval; status.md §5 golden). 0
                          disables. NOTE: detection is post-hoc — a callback
                          that BLOCKS (never returns) freezes the loop and is
                          reported only when it thaws; the live bound is the
                          debug-only 5 s callback abort (§4.4-C.6). Honest
                          scoping of §16-B1 (http.md §2.8).
                          Fixed companions (justified, not CLI): pool-checkout
                          pending timeout 10 s — reaching it is a bug signal
                          (core.md §4 lease math makes checkout ≤ slots+1 in
                          practice); resolver job queue cap 1024 (bounded by
                          max_clients + 3×backends in flight); timer heap is
                          internal, no knob.
  NOTE: the probe transaction budget is NOT fixed here — it is the shared
  [orig §9] flag `--probe-timeout SEC` (default 5), inherited unchanged:
  async probes arm loop timers implementing the same whole-transaction bound
  (connect + head + body) on dedicated NON-POOLED connections (llamacpp.md
  §1, http.md §5.1/§6). It is *not* the 600 s non-stream request read
  timeout (§8).

Everything else — all [orig §9] flags, values, defaults, exit codes (0/2/3),
SIGINT/TERM graceful drain ≤ 30 s — is unchanged. `--version` output format
unchanged. Startup banner gains exactly one line: `io-model: epoll (ET)` etc.
```

## 12. Milestones delta ([orig §11])

- **M0** adds: reactor header + FakeReactor stub frozen with the rest.
- **M2** splits as §9; gate for M2b adds: reactor unit matrix (both backends
  on the dev machine + `--io-model poll` leg), stale-event/`EventHandle`
  tests green under ASan.
- **M3** `core`: gate = the **shared ticket-kernel suite** (fake clock,
  incl. `test_router_motivating`) passes unchanged in this build; the
  blocking-wrapper suite is threaded-only and not compiled here (core.md §5).
- **M4** `proxy`: gate adds **full transition-table coverage** — every row of
  the normative table in proxy.md §3.3 has ≥1 named green test — **plus the
  injected-illegal-event rejection test** (`test_rsm_illegal_event_rejection`)
  proving pairs outside the table take the violation path (§10 rule).
- **M5** unchanged + reactor integration tests (app-integration §5) and the
  CI matrix leg (`--io-model poll`) green before release.

## 13. Complexity migration ledger (required analysis 1)

For each blocking construct of the threaded variant: what replaces it, and
where the complexity now lives.

| Blocking construct (threaded) | Poll replacement | Where the complexity moved |
|---|---|---|
| Queue wait (`acquire` condvar, ≤250 ms predicate slices, `CancelFn` hangup probe) | `try_acquire(req, timeout, done) → Lease｜TicketId｜Reject` + `AdmitFn` continuation collected per admission pass and fired **after the pass completes, via `post()`** (never inside `release`/`on_health` — core.md §2); queue-timeout timer → `expire_ticket`; any client-Conn close → `cancel_ticket` | `core` queue **data structure** grows admission-decision functions (was interleaved with wait loop); proxy `Queued` state owns the timer + ticket + sink-observer wiring (proxy.md §3.3). The 250 ms slice/re-check logic is deleted outright |
| Connect (`socket` + blocking/`poll(timeout)`) | non-blocking `connect()` + `EINPROGRESS` + Out-interest + `getsockopt(SO_ERROR)` + connect timer | http client connect SM (http.md §5.2): edge-of-readiness bookkeeping, `EINTR`/`EALREADY`/`EISCONN` matrix per platform |
| SSE read (blocking `recv` loop on worker, 100 ms cancel slices) | In-interest → drain to `EAGAIN` through the chunk decoder state | http client relay SM (http.md §5.4): decoder carries partial-chunk state across wakeups; the cancel-slice polling is deleted (cancellation = same-thread state change + `cancel(OpId)`) |
| Client write (blocking write loop inside `Sink::write_chunk`; implicit flow control) | bounded `ConnBuf` + Out-interest only while non-empty + high/low water marks + upstream `pause_read` | `Sink`/`ConnBuf` (http.md §3–4) and proxy `RelayingBody[bp_parked]` parking (proxy.md §3.3 rows 29–30; `Flushing` is final-flush-only); backpressure becomes *explicit, tunable, observable* — but observability stays OUT of the shared `/stats` golden (R9): sustained high-water parking emits poll-only `EvAlert{bp_stall}` (rate-limited) + a debug log counter, never a `bp_pauses` stats field — instead of a thread parked in the kernel |
| DNS (`getaddrinfo` on worker) | numeric fast path on loop (`inet_pton`); named hosts → 1 resolver thread + `post()` result; 60 s cache on loop; coalesced pending jobs per host | `http::Resolver` (http.md §5.6): job queue, coalescing, in-flight caps, timeout composition into `--connect-timeout`; proxy `DnsResolving` state |
| Timers (condvar `wait_for`, `poll` timeouts, ticker sleep, reaper sleeps) | single binary min-heap (`add_timer/cancel_timer`), lazy cancel by generation | reactor (http.md §2); each former sleeper becomes one small armed-timer site, listed exhaustively in http.md §6 |
| Shutdown drain (stop flags + `notify_all` + ordered joins) | drain machine **on the loop**: stop accept (drop listen fd) → `Reject::Shutdown` every ticket → watch in-flight set vs. 30 s drain timer → force-close remainder | app shutdown machine (app-integration §2) — replaces join-order bookkeeping with an explicit state list |
| Console write (T5 blocking stderr) | **unchanged** — view thread with its own condvar tick survives by design (README dec. 14) | nowhere; deliberately kept off the loop |
| Connection cap (`--max-clients` pool semaphore-ish accounting) | counter in the loop's accept path; over-cap → immediate 503 as before | server SM accept path (http.md §3); trivially simpler than the thread-pool version |

Net: complexity left the *implicit and distributed* domain (thread stacks,
kernel-blocked states, wake-up races, lock ordering) and entered two explicit,
testable places — the reactor (fds × interests × timers × generations) and the
proxy request state machine (states × events × transitions). Both are FakeReactor-
testable with 100% transition coverage.

## 14. Thread inventory of the poll version (required analysis 2)

Exactly **3 threads**, minimum defensible:

| # | Thread | Keep/eliminate | Justification |
|---|---|---|---|
| T1 | reactor loop (= main) | keep | the architecture; running it on `main` removes a join and keeps `signal(7)` semantics simple |
| T2 | status view | keep | stderr can block (flow-controlled terminal, stalled pipe, `--log-file` on a full disk). Folding it into the loop lets one blocked `write()` stall **all** connections — the exact hazard the original T5 existed for. Console rendering of `/stats` + golden format is otherwise unchanged |
| T3 | DNS resolver | keep | `getaddrinfo` is blocking and may talk to the network (NSS, mDNS). On the loop it is prohibited (README dec. 7). One thread suffices: v1 hostnames are static config, resolution is rare (connect-time, 60 s cache), jobs are coalesced per host, and numeric hosts (the common `127.0.0.1`/tunnel case) never touch it at all |
| — | accept thread, worker pool, maintenance ticker, health poller | eliminated | accept = listen-fd callback; workers = request SM; ticker = loop timer (sweep/reap/erase-drain/gauges); poller = per-backend due-timers firing async probes (§3.2) |

Rejected additions, with reasons: **DNS pool > 1 thread** — slow-resolver
outage would then delay *other* backends' new connections only through the
shared queue, which is already per-job FIFO; one thread + per-host coalescing
+ a bounded queue (1024, overflow → `ConnectDns` "resolver overloaded") is
adequate and keeps the thread count honest. **CPU/compute pool** (parse/
digest off-loop) — rejected for v1 (README dec. 12): adds result marshaling
back onto the loop anyway (routing needs the digest in-order), and the measured
cost model (≥300 MB/s parse vs. network+inference latency) only bites for
multi-MB bodies; the stall detector makes it visible and §16-B1 bounds it; the
`Inspecting` state is the designed re-entry point should it ever be moved
off-loop.

## 15. Lock inventory delta (required analysis 3)

| Lock | [orig] | poll variant | Why |
|---|---|---|---|
| L1 server conn registry | mutex | **gone** | loop-private table (`EventHandle`-keyed) |
| L2 client pool (per backend) | mutex | **gone** | pools loop-private; there are no concurrent checkout callers |
| L3 core lock | mutex | **gone in release; `LLMP_ON_LOOP` assert in debug** | single writer/reader = loop; debug catches the "called core from the view thread" class of bug. `Lease` dtor, `AdmitFn`s, `on_health` all assert loop thread |
| L4 `StatusModel` | mutex | **survives (leaf)** | loop writes (emit, gauge push), view thread reads (snapshot/render); nothing else touches it |
| L5 logger | mutex | **survives (leaf)** | loop, view, resolver threads all log |
| L6 EvictSink queue | mutex | **gone** | producer and consumer both on the loop; the cap-256/drop-oldest/overflow-alert *behavior* is retained (llamacpp.md §3) |
| L7 `ModelRegistry` | mutex | **gone** | writer (async probe result callback) and reader (`/v1/models` handler) both run on the loop |
| R1 reactor handoff | — | **new leaf** | the one genuinely cross-thread structure: `post()` FIFO + wake fd (loop↔resolver); held across nothing |

Acquisition order: nothing nests (all leaves) → deadlock-free by construction.
The original's AB-BA class (L3↔L4 via gauge pull) is structurally eliminated
by gauge push (status.md §3).

## 16. Behavioral deltas (required analysis 4) — explicit and exhaustive

Client-visible behavior (CLI, endpoints, status codes, bodies, headers,
routing decisions, event stream, error taxonomy, framing) is identical. The
deltas that exist:

| # | Delta | Kind | Bound / mitigation |
|---|---|---|---|
| B1 | **Head-of-line CPU coupling:** while the loop parses/digests/scores for one request (sync states `Inspecting`, routing), no other connection is serviced. Worst case at defaults ≈ 64 MiB body parse ≈ ≤ 215 ms (@ ≥300 MB/s); typical chat bodies (<1 MiB) ≈ < 5 ms | latency tolerance | `--loop-stall-warn` (default 0.25 s) emits `EvAlert{loop_stall}` + JSONL record; integration asserts inter-chunk relay latency < 25 ms (proxy e2e) only for bodies ≤ 1 MiB — matching [orig proxy §3] which never tested multi-MB streams for inter-chunk latency; future: `Inspecting` is the designed off-load point (README dec. 12) |
| B2 | **Operator-visible additions:** banner `io-model` line; `EvAlert` codes `loop_stall` / `loop_exception` / `bp_stall` (additive code strings in the SHARED enum — [orig §5.4] names all three as poll-only producers); `--io-model`/`--relay-buf-*`/`--loop-stall-warn` flags. **NO `/stats` additions** — the `/stats` pinned field list is a shared golden (status.md §3); bp telemetry lives in `EvAlert{bp_stall}` + debug log only | additive, operator-facing | additive-only event schema is the [orig] convention (status §3 JSONL "additive changes only") |
| B3 | **Queued-client hangup detection is faster:** ≤ 1 loop iteration (µs–ms) vs ≤ 250 ms cancel-slice [orig §7.2]. FIFO slot frees sooner | strict improvement | pinned by shared `test_router_motivating_cancel_hangup` logic + e2e: no *maximum* is violated (250 ms was an upper bound) |
| B4 | **Admission latency:** the capacity transition + admission decision run synchronously inside the releasing `Lease` dtor / `on_health` call (no condvar wake jitter); the admitted waiter's `AdmitFn` then fires after the pass completes, via `post()`, in the same iteration (core.md §2) | strict improvement, but note | admission *ordering* (FIFO, bound-owns-releases, head-of-queue) is identical; an integration test that observed sub-ms wake jitter may see different — but not out-of-tolerance — timestamps; all timing assertions go through `test::latency()` slack. At the **exact** queue-timeout deadline the 429-vs-admit outcome is now decided by the pinned per-iteration event order (**timers before fd events before posts** — http.md §2.6), replacing the threaded variant's OS-scheduling race (D6/P8 closure) |
| B5 | **Timer granularity:** former `poll(timeout)` waits become heap timers; loop wakeup latency ≤ 1 ms scheduling slop (heap top computed into the backend wait timeout exactly, so nominal fires are exact) | tolerance | ≤ 1 ms added to every former timeout, well inside `LLMP_TEST_SLACK`; no timeout default changes |
| B6 | **Console gauges freshness:** status-line gauge values are loop-pushed (worst case one loop iteration stale) instead of pulled at render time | none observable | push happens on every state change + tick (C18), so values are ≥ as fresh as the 10 s render cadence can show |
| B7 | **fd count:** +1 (epoll/kqueue fd) +1/+2 (wake eventfd on Linux / self-pipe on BSD) vs the threaded variant's identical per-connection fd usage; −N thread stacks (memory, not fds); fd-budget constant `+32→+8` slightly lowers the RLIMIT-tight `max_clients`-reduction threshold and changes banner text | resource | § app-integration §4 RLIMIT analysis |
| B8 | **`Sink::probe_hangup()` removed from the http API** (event-driven EOF replaces it); `write_chunk` returns false on gone-client identically | internal API only | not client-visible; proxy consumes the hangup observer callback instead |
| B9 | **Negative DNS caching 5 s** (http.md §5.6): a failed named-host lookup is cached 5 s; the threaded variant re-resolves per connect attempt | timing, practically invisible | outcomes converge via the health SM (unhealthy → `--offline-probe-interval` 60 s re-probe dominates); declared here per the audit (D4); bounded staleness ≤ 5 s |
| B10 | **`/stats` rendering location:** rendered on the loop (fresh loop-owned sources filled into the shared Snapshot shape) instead of on the view thread via gauge-pull; the "snapshot() is the only read path" MVC property is **amended for `/stats` only** (console/JSONL still render via `snapshot()` on T3) | internal | status.md §3; JSON output is the SHARED pinned golden — byte-identical across variants (`test_render_stats` shared exact-field golden); no cross-thread request path is added (the loop answers the request itself) |

Closed as NON-deltas by the convergence batch ([../llmp README #17],
[../llmp/llmp-spec.md §7.2/§8]): probe read bound (both variants use the
shared `--probe-timeout` 5 s whole-transaction budget on dedicated non-pooled
connections — the old "5 s vs 600 s" delta never existed as claimed;
llamacpp.md §1) and queued-client idle closing (both variants SUSPEND
`--client-idle-timeout` while queue-waiting — http.md §3.2).

No other differences are permitted; anything discovered in implementation is a
spec bug — either fix behavior to match or amend this table (review gate).

## 17. Shared-contract reuse (required analysis 5)

**The byte-shared surface is exactly the shared-seam manifest of
[../llmp/modules/00-infra.md §1.1]** (same files compiled into both builds;
the two checkouts are kept identical by `scripts/shared-sync.sh --check`,
00-infra §2):

| Artifact | Files/tests | Proof of identity |
|---|---|---|
| `json` module + golden vectors | entire module incl. `canonical_prompt`, volatile-key set, 0x00–0x05 separators, parse-order rule | `test_canonical_prompt`, `test_fuzz_smoke` run unchanged in both builds |
| `util` (superset) | time/log/str/hash (`test_hash` golden H2 vectors)/ring/signal/argparse machinery | new Options fields + flags are additive-only; all `test_argparse` cases shared, new-flag cases poll-only; `loop_assert.hpp` is a poll-consumed header-only add |
| `status` **event-schema headers + goldens + pinned `/stats` field list** | `events.hpp` (incl. the shared `EvAlert` code enum, [orig §5.4]), console goldens, JSONL key sets, `render_stats` field list incl. `oldest_lease_age_s` + `queued_oldest_age_s` | `test_model_apply`, `test_console_golden`, `test_jsonl_schema`, `test_render_stats` (exact-field golden, identical file both builds — NO poll-only fields, no `bp_pauses`) shared. `model.hpp` gains `update_gauges`/`Gauges` in the poll build — gauge plumbing is **poll-side delta**, not part of the byte-shared list; its tests are poll-only (status.md §3/§5) |
| `core` ticket-first kernel | digest, affinity, policy, ticket/queue kernel incl. bound-owns-releases, warm refresh, health SM, exclude semantics — every kernel source; the threaded blocking `acquire()` lives only in `router_wait.cpp` [../llmp/modules/core.md §1] and the poll build does not compile it | **the shared ticket-kernel suite runs unchanged in both variants (fake clock); blocking-wrapper and transport tests are threaded-only; scenario/integration suite is a BEHAVIORAL contract run against either binary** (core.md §5 — that sentence is the entire reuse claim, stated identically on both sides) |
| `http` pure layer | `message.hpp` (Request/Response/Headers) and `SseObserver` — transport-free pure headers kept byte-identical by `shared-sync` alongside the manifest; `<llmp/http/framing.hpp>` is THE manifest entry (head parser + chunked codec, extracted pure byte-in/byte-out — poll consumes the SAME file, not a parallel implementation; http.md §1) | `test_chunked`, `test_framing`, `test_sse_observer` unchanged — the relay-preservation invariant is enforced by this shared layer |

**Behavioral contracts (shared as behavior, NOT as identical sources):**
`mockllama` — same CLI surface, same wire behavior, built per-variant on that
variant's `http` (in this repo on the poll `http`; the byte-for-byte claim is
withdrawn — the handler signature differs, app-integration §5);
`tests/integration/` scenario suite — subprocess CLI + wire assertions, run
against either binary through a per-variant driver transport shim
(app-integration §5). The threaded-only suites (`test_acquire_wrapper`,
`test_threading_smoke`) are not compiled in the poll build (core.md §5).

**Transport interface question — recommendation: NO unified blocking/async
transport interface** (README dec. 13). Reasoning: (a) the shapes are
duals — a blocking call *is* a parked thread whose continuation is the rest of
the function; hiding `on_head/on_chunk/on_done` behind a "maybe-async"
interface forces either a callback API onto the threaded variant (rewriting
its proxy anyway) or a future/promise await on the loop (which is blocking-in-
disguise and stalls the loop — the one prohibited thing); (b) backpressure
semantics differ *structurally* (kernel-blocked writer vs. water-marked buffer
+ interest toggle) and would leak through any interface that pretended
otherwise; (c) the shared-code goal is already achieved where it matters —
above the transport (core/proxy pure helpers) and at the wire (message/
framing/SSE codecs) — and identity of *behavior* is enforced by the shared
integration suite, which is stronger than identity of *type signatures*. What
IS shared as a contract at the transport boundary: the pinned `http::Error`
enum (plus poll-only members `Cancelled`), the framing invariant [orig §8],
and every timeout/error-mapping rule of [orig §7.3], so the two `http`
implementations are behaviorally interchangeable black boxes to `proxy`/
`llamacpp` even though their call shapes differ.

**Maintainability argument:** a fix to routing, canonicalization, digest,
event schema, console format, or the `/stats` shape lands *once* in the shared
seam and both variants inherit it; a fix to a mockllama behavior or an
integration scenario lands once as a **behavioral** edit (same CLI surface,
same wire assertions) and both per-variant drivers inherit it — with the
scenario suite run against each binary as the conformance oracle. What exists
twice: `src/http` (transport half), `src/proxy` orchestration, the gauge
plumbing, **and the `llamacpp` I/O surface** (the entire `Adapter`/
`HealthPoller` call layer is rewritten to `*_async`; only `select_erase_targets`
and the decision rules are shared — llamacpp.md §1), plus the per-variant
mockllama build and integration driver shims (app-integration §5).

## 18. Future-proofing hooks delta ([orig §12] still applies in full)

Poll-variant-specific swap points, none implemented in v1:

- **`Inspecting` off-load:** the request SM boundary between `BodyReading` and
  `Queued` is where a compute pool (parse/digest off-loop, results posted
  back) would slot in if multi-MB bodies ever make §16-B1 matter.
- **io_uring backend:** a fourth `Reactor` implementation; the interface
  already models edge semantics, generation counters, and timers — an io_uring
  backend changes only the backend class.
- **Timer wheel:** swap inside the reactor if timer counts ever grow beyond
  heap-efficient (README dec. 5).
- **Variant merge:** if both builds ever share one binary, `--io-model` gains
  `threaded`; until then the values are reactor backends only.
- All [orig §12] hooks (multi-model, measured routing, robust transport, ssh
  tunnels, config file, dashboard) are unaffected: they live above the
  transport or in the shared code.

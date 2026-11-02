# Module — proxy (poll variant) — REPLACEMENT SPEC

Depends on: `util`, `json`, `http`, `core`, `status`, `llamacpp`
([orig §10]). This file **replaces**
[../../llmp/modules/proxy.md](../../llmp/modules/proxy.md) (`[op §n]` below =
a section of the superseded threaded proxy spec). Routing/auth/error
**decisions** are identical to `[op §2]` — this rewrite changes only the
*sequencing vehicle*: the blocked worker function becomes an explicit
**request state machine (RSM)** driven by loop events. **The
no-handler-ever-blocks rule** (llmp-spec §3.1) is this module's first law:
every event handler runs in bounded time, does no syscall that can block,
and returns.

## 1. Shared pure helpers (same files as the threaded variant)

`classify`, `parse_body`, `translate_reject`, header-rebuilding rules
(`Host`, `X-Forwarded-For`, `X-LLMP-Session`, copy-list `[op §2]` step 7),
path-prefix join, `usage`/`timings.predicted_per_second` extraction
(C7b — parse-at-stream-end, silent failure), OpenAI-shaped error bodies
and type strings, 405/404 rules, `/health` always-200, `/stats` =
`render_stats(Snapshot)` with the SHARED golden field list (status.md §3 —
the renderer + `test_render_stats` are byte-shared; the snapshot *fill*
path is loop-side here): **shared pure code**. `test_classify_parse`
(pure-helper table test) is inherited byte-for-byte; `test_auth` and
`test_models_health_stats` are behavioral-contract checks re-driven on the
poll Server SM (§6) — same wire assertions, per-variant driver.

## 2. Public API (frozen sketch)

```cpp
namespace llmp::proxy {
class Pipeline {
 public:
  struct Deps {                       // [op §1] fields minus atomic cancel:
    core::Router& router; core::AffinityIndex& affinity;
    core::BackendRegistry& registry; llamacpp::ModelRegistry& models;
    status::StatusModel& status_model; const util::Options& opts;
    std::map<std::string, http::Client*> clients_by_backend;
    http::Reactor& reactor;           // NEW: timers, no-block auditing
    // stop_requested reached via reactor-owned shutdown latch, not an
    // atomic ref: the loop's drain machine tells pipelines to refuse.
  };
  explicit Pipeline(Deps);
  // The http::Server handler (C1b). Creates an RSM, drives Inspecting
  // synchronously, and returns. The RSM lives in a loop-owned registry
  // until Done (then: sink.finish/keep-alive bookkeeping + erase).
  void handle(std::shared_ptr<http::Server::RequestCtx>, http::Server::Sink&);
  // shutdown machine hook (app-integration §2) — semantics MUST match the
  // shared test_shutdown ([../../llmp/modules/app-integration.md §3]):
  //   QUEUED tickets → cancel_ticket(id, Reject::Shutdown) → 503;
  //   IN-FLIGHT relays (RelayingHead/RelayingBody/Flushing) are NOT touched:
  //   they DRAIN (complete normally) up to the 30 s grace. Only the app
  //   machine's grace-expiry force path aborts them — truncated stream,
  //   NOT 503 (the head was already sent; proxy.md §3.3 shutdown rows).
  void abort_all(util::TimePoint);    // queued-only 503; relays drain (R10)
  size_t active() const;              // gauge source (loop-pure)
};
}
```

## 3. The request state machine

### 3.1 States (normative enum; `St` per llmp-spec §5)

| State | Owner of what | Entry invariant / work done (all synchronous, bounded) |
|---|---|---|
| `Accepted` | http Server SM | conn fd registered |
| `HeadReading` | http | head accumulating (http.md §3.2) |
| `BodyReading` | http | body accumulating, limits, 100-continue; **buffer = `RequestCtx.body`, owned here, survives all later states incl. retries** |
| `Inspecting` | proxy | auth → JSON parse → `canonical_prompt` → `make_digest` → session resolve (`AffinityIndex::resolve`; header override [op §2] step 3). 4xx short-circuits to `Completing`. CPU note: llmp-spec §16-B1 |
| `Queued` | proxy+core | `try_acquire(req, queue_timeout, done)` returned `TicketId`; queue-timeout timer armed (`inf` → NO timer); **no client idle timer runs for this conn** ([orig §7.2/§8] suspension — http.md §3.2); ANY close of the client Conn (EOF/HUP via `Sink::set_hangup_cb`, llmp-initiated close, exception abort, shutdown) → `cancel_ticket` first (§3.5 invariant) |
| `DnsResolving` | http client | parked on resolver result (C22); connect timer (DNS included) armed |
| `UpstreamConnecting` | http client | non-blocking connect, Out-interest, `SO_ERROR` check |
| `UpstreamWriting` | http client | request head+raw body flushing through upstream `ConnBuf` (partial-write flush state) |
| `RelayingHead` | http client | waiting for upstream response head; 600 s timer iff non-stream |
| `RelayingBody` | proxy | chunk-decoded bytes → `Sink::write_chunk` verbatim + `SseObserver` feed; t/s progress bookkeeping; `bp` hooks wired — water-mark parking is the **`bp_parked: bool` sub-flag HERE** (high → `pause_read`, In-interest dropped, `bp_parked=true`; low → `resume_read`, `bp_parked=false`; http.md §4). NOT a separate state |
| `Flushing` | http | **final flush only** — sink write buffer draining after `finish()`/force decision; upstream side already closed/returned, lease already released; no water-mark parking happens here (nothing upstream left to pause) |
| `Completing` | proxy | record assembly: `usage`/`timings` parse (C7b), `EvRequestDone`, `drop_ref`, `affinity.touch`, Lease destruction (on loop — core.md §2 assert), sink finish/close decision |
| `Done` | — | terminal; RSM erased from registry this iteration or after `Flushing` handoff |

There is **no `Aborted` state**: aborts *after `EvRequestStart`* are
*transitions* (with an abort reason recorded in the machine) converging on
`Completing` (rows 19/27 run its bookkeeping inline; sink writes are skipped
once the client is gone) or `Flushing`, so the completion bookkeeping exists
exactly once — the `[op §2]` step-9 rules (`client_aborted`,
`upstream_failed` flags) are literally the same code. Aborts **before**
`EvRequestStart` (rows 4/10/15) end silently at `Done` — nothing was ever
started, so there is no record to assemble.

### 3.2 Event taxonomy

`ev_request_complete` (http→proxy), `ev_parse_ok|err`, `ev_admit(Lease|
Reject)` (core `AdmitFn` delivered via `post()` — never re-entered from the
kernel, core.md §2), `ev_ticket_timeout` (`expire_ticket` timer → resolves the
ticket, arriving as `ev_admit(Reject::QueueTimeout)`), `ev_client_eof` (sink
hangup cb — fired on peer EOF/HUP **and** on any llmp-initiated close of the
conn, §3.5), `ev_dns_ok|err`, `ev_connected`, `ev_upstream_head`,
`ev_upstream_chunk`, `ev_upstream_eof`, `ev_upstream_error` (defined ONLY
where an upstream op exists — `DnsResolving` onward; there is no upstream
before `DnsResolving`, so any `ev_upstream_*` in `Accepted`…`Queued` is an
illegal event by definition), `ev_watermark(high|low)`, `ev_flushed`,
`ev_shutdown` (loop drain machine, app-integration §2), `ev_loop_exception`
(dispatch-site catch injected for the RSM's conn, §5.1).

### 3.3 Normative legal-transition TABLE (the contract; the diagram is informative)

**The table below is THE normative artifact** — tests walk it, the M4 gate
measures it (llmp-spec §12), and **no transition exists outside it**: an
(state, event) pair not listed takes the violation path (LOG_ERROR +
R5-close + debug abort), pinned by `test_rsm_illegal_event_rejection`. The
ASCII diagram after the table is informative only. The historical
diagram-vs-text contradictions are resolved here, once: (a) **state count =
13** — the llmp-spec §5 enum, this table, and `test_rsm_transitions` all say
13 (the old "all 14 states" test text counted a bp-parking pseudo-state that
is NOT a state); (b) **`Flushing` = final flush ONLY** — water-mark parking
is the `bp_parked: bool` sub-flag of `RelayingBody` (rows 29–30), never a
`RelayingBody ⇄ Flushing` cycle; (c) the **re-admit edge enters at the §3.3a
Upstream-entry rule**, not "somewhere in the relay column".

Columns: **Timers** — I = client idle, Q = queue-ticket, C = connect(+DNS),
R600 = non-stream read, G = shutdown grace (owned by the drain machine,
listed where it decides the row); `+` set / `−` cancel on the transition.
**Buffers** — B = `RequestCtx.body`, S = sink write buffer, U = upstream
`ConnBuf`, L = `Lease`, T = `TicketId`.

| # | State | Event | Next | Actions | Timers | Buffers | Test |
|---|---|---|---|---|---|---|---|
| 1 | Accepted | (read interest) | HeadReading | http SM: head accumulates | +I | — | `test_server_basic` |
| 2 | HeadReading | head complete, no body expected | Inspecting | `Handler` invoked (C1b) | I held | B opens | `test_server_basic`, `test_rsm_transitions` |
| 3 | HeadReading | malformed / 414 / 431 / 100-continue decision | HeadReading or Completing | framing rules [orig §8]; 4xx short-circuit | I held | B | `test_server_basic` |
| 4 | HeadReading/BodyReading | ev_client_eof | Done | final-drain then close; undelivered request dies silently | −I | B freed | `test_server_basic` (EOF-mid-head/body) |
| 5 | BodyReading | body complete | Inspecting | 413 path if > `--max-body-bytes` | I held until dispatch | B sealed (survives all later states incl. retries) | `test_server_basic`, `test_rsm_transitions` |
| 6 | Inspecting | ev_parse_err | Completing | 400 OpenAI-shaped; nothing routed | — | B → reply | `test_classify_parse` |
| 7 | Inspecting | ev_parse_ok → `try_acquire` = `Lease` | §3.3a entry | index+`add_ref`, `EvRequestStart`, `post_stream` | −I (request in flight; I re-arms only at keep-alive reset) | +L | `test_rsm_transitions`, `test_router_motivating` (kernel side) |
| 8 | Inspecting | ev_parse_ok → `try_acquire` = `TicketId` | Queued | arm Q (`inf` → NO timer); register hangup cb; `EvQueue` | **no I** (suspended, http.md §3.2); +Q | +T | `test_rsm_transitions`, `test_server_idle_suspended_queued` |
| 9 | Inspecting | ev_parse_ok → `try_acquire` = `Reject` | Completing | `translate_reject` → 503/503/429 (`NoHealthyBackend`/`Shutdown`/`BoundFull` — the ONLY at-enqueue Rejects; QueueTimeout is ALWAYS a ticket outcome) | — | B → reply | `test_rsm_transitions`, `test_ticket_kernel_lifecycle` (kernel side) |
| 10 | Inspecting | ev_client_eof | Done | finish Inspecting (bounded), skip relay; no ticket ever exists | −I | B freed | `test_rsm_cancel_matrix` |
| 11 | Inspecting | ev_shutdown | Completing | refuse new work → 503; no ticket ever exists | −I | B → reply | `test_rsm_shutdown_states` |
| 12 | Queued | ev_admit(Lease) | §3.3a entry | index+`add_ref` (incl. re-admit), `EvRequestStart`; T consumed | −Q | T→L | `test_rsm_transitions`, `test_router_queue` (kernel side) |
| 13 | Queued | ev_admit(Reject: NoHealthyBackend) | Completing | 503 via `translate_reject` | −Q | T consumed | `test_router_failover` (kernel), `test_rsm_cancel_matrix` |
| 14 | Queued | ev_ticket_timeout → ev_admit(Reject: QueueTimeout) | Completing | 429 + `Retry-After: 1` [orig §7.2]; `EvQueueTimeout` emitted kernel-side before the `AdmitFn` | −Q | T consumed | `test_ticket_kernel_lifecycle` (exact fake time), `test_queue_e2e` |
| 15 | Queued | ev_client_eof / ANY conn close (§3.5) | Done | `cancel_ticket(id, Shutdown)` → `AdmitFn` fires ONCE with Reject; silent Done (no write to a dead socket) | −Q | T consumed | `test_rsm_queued_hangup_fastpath`, **`test_rsm_close_cancels_ticket`** (mandatory, §3.5) |
| 16 | Queued | ev_shutdown | Completing | `cancel_ticket(id, Shutdown)` → 503 (queued-only 503 — `abort_all`, §2) | −Q | T consumed | `test_rsm_shutdown_states`, `test_shutdown` (integration) |
| 17 | DnsResolving | ev_dns_ok | UpstreamConnecting | cache write; connect starts inside the remaining C budget | C held | U opens | `test_resolver`, `test_dns_async` |
| 18 | DnsResolving | ev_dns_err (`ConnectDns`) | §4 retry / Completing | retry steps ①–⑦; 502 when attempts exhausted | −C | U none | `test_rsm_retry_reentry` |
| 19 | DnsResolving/UpstreamConnecting/UpstreamWriting | ev_client_eof | Completing (inline — post-`EvRequestStart` abort runs §3.1 bookkeeping; no sink writes, client gone) | `client.cancel(OpId)` (conn NEVER pooled); **`client_aborted`, no health penalty**; `EvRequestDone` + `drop_ref` exactly once; lease released | −C | L released, U closed | `test_rsm_cancel_matrix` |
| 20 | DnsResolving/UpstreamConnecting/UpstreamWriting | ev_shutdown | Completing | cancel op + release lease → 503 (client head NOT yet sent → 503 legal) | −C | L released | `test_rsm_shutdown_states` |
| 21 | UpstreamConnecting | ev_connected | UpstreamWriting | `SO_ERROR`==0; head+body into U, Out-interest | C held until write done | U | `test_client_basic`, `test_connect_matrix` |
| 22 | UpstreamConnecting | connect error / C expiry | §4 retry / Completing | `on_health(false)` [orig §7.3]; exclude++ | −C | L released on retry | `test_rsm_retry_reentry` |
| 23 | UpstreamWriting | write complete | RelayingHead | arm R600 iff non-stream; stream → no read timer | −C, +R600? | U draining | `test_client_stream` |
| 24 | UpstreamWriting | write error (`SendFailed`) | §4 retry / Completing | as row 22 | −R600 | — | `test_rsm_retry_reentry` |
| 25 | RelayingHead | ev_upstream_head | RelayingBody | `Sink::write_head` (verbatim status/headers minus hop-by-hop, + `X-LLMP-Backend`); **client head sent ⇒ every later abort TRUNCATES, never 503** | R600 held iff non-stream | S opens | `test_relay_nonstream`, `test_relay_stream` |
| 26 | RelayingHead | ev_upstream_error / R600 expiry / RecvEof **before head** | §4 retry / Completing | treated as connect-failure [orig §7.3] | −R600 | L released on retry | `test_rsm_retry_reentry`, `test_retry` |
| 27 | RelayingHead/RelayingBody | ev_client_eof | Completing (inline — sink sticky-gone, finish skipped) | `cancel(OpId)` immediately (slot freed early — same as threaded); `client_aborted=true`; `EvRequestDone` + `drop_ref` exactly once (§3.1 law) | −R600 | L released, U closed | `test_client_abort`, `test_rsm_cancel_matrix` |
| 28 | RelayingBody | ev_upstream_chunk | RelayingBody | relay verbatim + `SseObserver` + progress (≥1 s throttle) | — | S grows | `test_relay_stream` |
| 29 | RelayingBody | ev_watermark(high) | RelayingBody [`bp_parked=true`] | `client.pause_read(op)`; sustained parking → rate-limited `EvAlert{bp_stall}` + debug counter (NOT `/stats` — §16-B2/R9) | — | S plateaued at high+≤64 KiB | `test_rsm_backpressure_relay`, `test_backpressure` |
| 30 | RelayingBody | ev_watermark(low) | RelayingBody [`bp_parked=false`] | `client.resume_read(op)` + mandatory drain-check (http.md §2.4) | — | S draining | `test_rsm_backpressure_relay` |
| 31 | RelayingBody | ev_upstream_eof | Completing | usage/timings parse (C7b), `EvRequestDone`, `drop_ref`, `touch`, Lease dtor; `finish()` decision per framing | −R600 | S flush pending | `test_relay_stream`, `test_relay_nonstream` |
| 32 | RelayingBody | ev_upstream_error (mid-stream) | Completing | truncated stream, NO in-band error [orig §7.3]; `upstream_failed=true`; **no health penalty** (post-head never retries) | −R600 | U closed | `test_rsm_cancel_matrix` |
| 33 | RelayingHead/RelayingBody | ev_shutdown | *(same state — DRAIN)* | **DRAIN (R10):** keep relaying normally; NO abort, NO 503 (head already sent). Completion proceeds through rows 31/35 as usual while the drain machine waits | G decides | unchanged | **`test_rsm_shutdown_drain_relay`**, `test_shutdown` (integration: in-flight stream COMPLETES ≤ grace) |
| 34 | RelayingHead/RelayingBody/Flushing | grace expiry (G fires; drain machine force step) | Completing | force: `cancel(OpId)`, truncated stream, `upstream_failed=true`, record status 0, console `done` suppressed; **NOT 503** | −all | all released | `test_rsm_shutdown_states`, `test_rsm_shutdown_drain_relay` |
| 35 | Completing | (bookkeeping done) | Flushing if sink buffer non-empty, else Done | see row 31 actions; exactly-once sink finish/lease release proven here | — | L released exactly once | `test_lease` (kernel), `test_rsm_transitions` |
| 36 | Flushing | ev_flushed | Done | keep-alive reset (new SM generation, same slot) or close | +I (fresh silence window) | S empty | `test_server_basic` (keep-alive 2 req/conn) |
| 37 | Flushing | ev_client_eof | Done | close; gone-client bookkeeping as [oh §2] | — | S dropped | `test_server_stream` (`client_gone` sticky) |
| 38 | any | ev_loop_exception (§5.1) | Done | R5-close path; `EvAlert{loop_exception}`; loop continues | −all | all released | **`test_rsm_loop_exception`**, `test_loop_exception_boundary` |
| 39 | Done | — | (erased this iteration) | registry erase; `AdmitFn`/sink-finish/lease-release all proven exactly-once | — | all freed | `test_rsm_transitions` |
| 40 | HeadReading/BodyReading | ev_shutdown | *(same state — DRAIN)* | never dispatched past `begin_shutdown` (§3.4 row 1): in-flight head/body finishes normally or the conn closes at grace expiry; silent Done, no reply | G decides | B freed | `test_rsm_shutdown_states` |
| 41 | Flushing | ev_shutdown | *(same state — DRAIN)* | final flush continues; force-close at grace expiry (row 34) | G decides | S drains | `test_rsm_shutdown_states` |

**§3.3a Upstream entry point (pinning the re-admit edge the old diagram left
open):** admit and re-admit enter at **`UpstreamConnecting`** when the
backend's address is cached or numeric (`inet_pton` fast path), and at
**`DnsResolving`** only when the cache is cold/stale — both arm/continue the
single connect timer C (DNS-inclusive), so the budget never doubles. Queue
re-admit (row 12) uses this exact entry; no special case.

```
informative diagram (NOT normative — the table wins on any disagreement):

 Accepted → HeadReading → BodyReading → Inspecting ──4xx──→ Completing
                                        │ try_acquire(req, timeout, done)
                    Lease ┌─────────────┼───────────────┐ Reject → Completing
                          ▼             ▼ TicketId      │
   [cold cache] DnsResolving ──► UpstreamConnecting     Queued ──timeout→ Completing(429)
                          ▲             │ ev_connected      │ ev_admit(Lease) → §3.3a entry
                          └─ ev_dns_ok  ▼                   │ eof/shutdown → cancel_ticket
                    UpstreamWriting → RelayingHead → RelayingBody [bp_parked flag]
        (retry loop §4 ↺ on pre-head errors)   │ ev_upstream_eof / error
                                               ▼
                  Completing → Flushing(final flush) → Done → keep-alive
```

Every row carries ≥1 named test; the union of the named tests IS the M4
transition-coverage measure (llmp-spec §12). `test_rsm_transitions` drives
every legal edge in table order and asserts exactly-once `AdmitFn`, exactly-
once sink finish, exactly-once Lease release **across all 13 states**
(the normative count: llmp-spec §5 enum).

### 3.4 Cancellation matrix (per state — the hard part, pinned)

| State | client hangup (`ev_client_eof`) | upstream death | shutdown | queue timeout |
|---|---|---|---|---|
| HeadReading / BodyReading | close conn (http) | n/a | accept already stopped; incomplete heads finish-or-close inside the drain window (never dispatched past `begin_shutdown`); force-close at grace expiry | n/a |
| Inspecting | mark gone; finish Inspecting anyway (cheap, bounded), then skip relay → Done; no ticket ever exists | n/a | finish step → `Completing` 503 refuse-new-work (table row 11); no ticket ever exists | n/a |
| Queued | `cancel_ticket` → Done (no response; §16-B3 fast path) | (backend down → §7.4 rules decide via admission pass: Wait keeps queueing, all-down grace → Reject) | `cancel_ticket` → Completing 503 | Completing 429 + `Retry-After: 1` [orig §7.2] |
| DnsResolving / UpstreamConnecting / UpstreamWriting / RelayingHead (pre-head) | close upstream op (`cancel(OpId)`, conn not pooled); **counts as `client_aborted`, no health penalty** (never mark backend unhealthy for a client-caused abort); release lease; Done | pre-head errors → retry path §4 (`on_health(false)` per [orig §7.3]) | cancel op + release lease; Completing 503 | n/a |
| RelayingBody / Flushing | close upstream op immediately (slot freed early — same as threaded [op §2]/[orig §7.3]), `client_aborted=true`, lease released via normal Completing bookkeeping | truncated stream, no in-band error [orig §7.3]; `upstream_failed=true`; client stream closed | **DRAIN, not abort (R10):** stream continues to natural end ≤ 30 s grace; only at grace expiry force-close (truncated stream — head already sent, **never 503**); flags as shutdown-interrupted (recorded `client_aborted=false`, status 0 in record; console `done` line suppressed for these) | n/a |

`Lease` is destroyed on exactly one of these paths in **every** case
(noexcept dtor, loop-thread assert — core.md §2); the RSM destructor is the
single release point (holds the Lease as a member; Done ⇒ dtor ran).

### 3.5 CLOSE ⇒ TICKET-CANCEL invariant (normative, single law)

**Any destruction path of a client `Conn` MUST cancel its outstanding
`TicketId` before the fd is closed.** Formally: at every `close(fd)` of a
client connection, `conn.ticket == nullopt || ticket_cancelled` holds —
idle close, write error, `ev_loop_exception` abort (§5.1), shutdown, peer
hangup, or the proxy's own Done path. Implementation: the http Server SM's
close path fires the sink's `hangup_cb` **on llmp-initiated closes too**
(own-close ⇒ hangup_cb, exactly once, http.md §3.1), and the `Queued` state's
hangup handler is the single cancel point (`cancel_ticket(id, Shutdown)` →
`AdmitFn` fires ONCE with Reject — first-resolver-wins makes double-fire from
a racing admit/expire impossible, core.md §2). This closes the audit's D5/P3
dangling-ticket hole: with `--queue-timeout inf` the only releases of a
queued ticket are hangup (any kind), shutdown, and the §3.3 rows — never a
silent leak of the ticket or its `EvQueue` depth.

**Mandatory test — `test_rsm_close_cancels_ticket`:** queued ticket (queue
timeout `inf`) + SERVER-SIDE close of the conn (not peer EOF) → `AdmitFn`
fires exactly once with Reject, `EvQueue` depth decrements, no ticket remains
in `Router::queued_total()`, no fd leak (ASan), FakeReactor has zero armed
timers left.

## 4. Retry across re-entry to `Queued` (pinned)

On `ev_upstream_error` **before head** (error set per [orig §7.3]:
`ConnectRefused/ConnectTimeout/ConnectDns/SendFailed/BadResponse`, and
`RecvEof/RecvTimeout` before head): ① `client.cancel(op)`; ②
`Router::on_health(attempted, false, err, now)` (immediate unhealthy,
unchanged); ③ lease member reset (release runs the admission pass; admitted
waiters' `AdmitFn`s arrive via `post()` after the pass — core.md §2);
④ append attempted id to the RSM's **persistent `exclude` vector** — it is
never cleared for the request's life, so every subsequent admission
(retry or queue wake) filters it (core.md §1); ⑤ attempts counter ++;
⑥ attempts > `--retries` → Completing with 502 OpenAI-shaped [op §3];
else ⑦ `try_acquire(req_with_exclude, opts.queue_timeout, done)` → `Lease`
(relays immediately, §3.3a entry) or `TicketId` (state = `Queued`, fresh
timer — a *fresh, higher* ticket number, fairness rule core.md §2) or
`Reject` → Completing. Body buffer (`RequestCtx.body`) is **never re-read
from the client and never re-encoded** — retries replay the same bytes.
Events: one `EvRequestStart` per attempt, one `EvRequestDone(retried=true)`
[op §2] — unchanged. Post-head failure never retries (truncation,
[orig §7.3]).

## 5. Relay & status bookkeeping (identical rules, loop-resident)

`[op §2]` steps 6–9 verbatim: index+add_ref at admit (including queue
re-admit), `X-LLMP-Backend` append unless `--no-backend-header`, chunk →
`Sink::write_chunk` verbatim + `SseObserver`, `EvRequestProgress`
throttled ≥1 s via timestamp, t/s resolution preferring
`timings.predicted_per_second` (C7b), `EvRequestDone` field rules,
`drop_ref`+`touch` at completion, 429/5xx heads relayed verbatim (a
backend's 429 is not llmp's queue failure). Backpressure integration: on
`ev_watermark(high)` → `client.pause_read(op)`; low → `resume_read(op)`
(http.md §4 chain). Parking telemetry = `bp_parked` debug counter +
rate-limited `EvAlert{bp_stall}` (shared enum name, poll-only producer,
llmp-spec §16-B2/R9) — **never a `/stats` field**.

### 5.1 Loop exception boundary (normative, R6)

Every reactor callback dispatch site (fd event, timer, posted fn —
http.md §2.9) wraps the callback in `try/catch(...)`. An escaping exception
from ANY callback, including deep inside an RSM transition, is converted to:
`EvAlert{loop_exception, what(), severity: warn}` (JSONL + console warn,
shared enum code, [../../llmp/llmp-spec.md §5.4]) → the affected request is
aborted **through the §3.5 close path** (ticket cancelled, lease released,
upstream op closed, sink finished-or-dropped) → **the loop continues**; no
exception may escape `Reactor::run()`. Threaded parity: the threaded variant
turns a throwing handler into a per-connection 500 [../../llmp/modules/http.md
§2]; here the equivalent blast radius is one request, achieved by catch at
dispatch rather than a thread boundary. **Honest caveat:** this bounds
*throwing* callbacks only — a wedged (non-throwing, blocking) callback still
freezes the entire loop, and the stall detector reports only AFTER the freeze
thaws (http.md §2.8; live detection is the debug-only 5 s abort).
Mandatory test `test_rsm_loop_exception` (+ reactor-level
`test_loop_exception_boundary`, http.md §7): inject a throwing callback
double (mid-relay chunk handler throws) → `EvAlert{loop_exception}` once,
that conn closed via §3.5, lease released, ticket (if any) cancelled, every
other connection keeps serving, loop iteration count keeps advancing.

## 6. Acceptance Tests (BEFORE implementation)

The shared scenario suite is a **behavioral contract** run against this
binary (subprocess CLI + wire assertions — llmp-spec §10/§17):
`test_classify_parse`, `test_auth`, `test_relay_nonstream`,
`test_relay_stream`, `test_no_client_identity`, `test_prefix_affinity_e2e`,
`test_retry`, `test_queue_e2e`, `test_client_abort`,
`test_models_health_stats`, `test_status_events` [op §3]. Added — the
FakeReactor matrix (this variant's core TDD artifact), names matching the
per-row Test column of the normative §3.3 table:

- `test_rsm_transitions`: drive **every legal edge of the §3.3 TABLE** (not
  the diagram) and assert exactly-once AdmitFn, exactly-once sink finish,
  exactly-once Lease release **across all 13 states** (normative count,
  llmp-spec §5); no allocations leak (ASan).
- `test_rsm_illegal_event_rejection` (**M4 gate**): inject illegal
  (state,event) pairs — e.g. `ev_upstream_error` in `Accepted/Inspecting/
  Queued` (no upstream exists), `ev_flushed` in `RelayingHead`, `ev_admit`
  twice on one ticket — and assert the violation path (LOG_ERROR + §3.5 close
  + debug abort in a death double), never silent state corruption.
- `test_rsm_cancel_matrix`: the §3.4 table as data — 4 cancel causes ×
  every state: assert recorded flags (`client_aborted`/`upstream_failed`),
  health side effects (client-caused abort never marks backend unhealthy;
  pre-head upstream death always does), lease released, upstream op closed,
  queue ticket state, status code/none delivered.
- `test_rsm_close_cancels_ticket` (**mandatory, §3.5**): queued ticket +
  server-side close → `AdmitFn` fires once with Reject; no leak with
  `--queue-timeout inf`.
- `test_rsm_retry_reentry`: A refuses → Queued (bound to A) with exclude
  {A} → B; asserts exclude survives a **queue wake** (B full, released
  later), §3.3a entry point on re-admit, attempts cap, 502 shape,
  byte-identical body replay (mockllama echo), one Start/attempt + one
  Done(retried).
- `test_rsm_backpressure_relay`: scripted slow client — upstream reads
  pause/resume per water marks (op-level observable), inter-chunk relay
  still byte-exact, `bp_parked` flag flips and a rate-limited
  `EvAlert{bp_stall}` fires on sustained parking (no `/stats` field — R9),
  zero **connection** timers fired during the scripted window (tick and
  probe timers explicitly excluded from the assertion — P10 fix).
- `test_rsm_shutdown_states`: `abort_all` from every state → per §3.4/§3.3
  rows 11/16/20: queued + pre-client-head → 503; no lost leases; drain
  completes.
- `test_rsm_shutdown_drain_relay` (**R10**): SIGTERM mid-relay → stream
  COMPLETES within grace (client receives the full body byte-exact); grace
  expiry variant (mockllama `--hold`) → truncated stream, **no 503**,
  `upstream_failed`, record status 0, console `done` suppressed; matches
  the shared `test_shutdown` [../../llmp/modules/app-integration.md §3].
- `test_rsm_queued_hangup_fastpath`: EOF while Queued → ticket gone in the
  **same iteration** (asserts §16-B3 improvement).
- `test_rsm_loop_exception` (§5.1): throwing RSM callback →
  `EvAlert{loop_exception}` once, request closed via §3.5, loop survives,
  other conns unaffected.

## 7. Agent Brief

You own `src/proxy/` and `tests/proxy/` orchestration (shared helpers with
the threaded owner — same file discipline as core.md §7). Sequence first
the shared pure tests, then the FakeReactor matrix, then loopback e2e. No
routing logic here [op §4]; if a transition needs a new decision, that
decision belongs to core and gets an admission-pass test there first. Every
PR touching a transition updates the §3.3 TABLE and its Test column in the
same commit — **the table is normative**; the diagram is commentary. A
transition you cannot express as a new table row with a named test is not
implemented.

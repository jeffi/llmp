# Module — app & integration (poll variant) — DELTA SPEC

Depends on: all. This file **amends**
[../../llmp/modules/app-integration.md](../../llmp/modules/app-integration.md)
(`[oa §n]` = a section of that spec). **`mockllama` is a BEHAVIORAL contract,
not a byte-shared source** (llmp-spec §17): same CLI surface, same wire
behavior, same state-file schema as the threaded tool, but built per-variant
on that variant's `http` — in this repo on the poll `http` (its server
handler uses the poll `Handler(shared_ptr<RequestCtx>, Sink&)` shape,
http.md §3.1). The scenario suite below is likewise a **behavioral
contract** — subprocess CLI + wire assertions run against either binary via
a per-variant driver transport shim (the threaded driver's blocking
`http::Client` calls have no poll equivalent, so the *driver* code is
per-variant; the scenarios/assertions are shared, one source of truth).
Docs deliverables [oa §5] unchanged plus a "reactor internals" appendix
pointer to llmp-spec §13–§17.

## 1. `main.cpp` wiring (replaces [oa §1] items 3–5)

```
parse_args → Options → validate → log_init                     (unchanged)
build: StatusModel → BackendRegistry → AffinityIndex(EvictSink=loop deque)
     → StaticWeightPolicy → Router(injecting ResolutionSink = reactor.post
       shim — the pass-collected AdmitFn delivery wire, core.md §2)
     → ModelRegistry
     → Reactor::create(opts.io_model, &model, opts)             ← NEW
     → per-backend http::Client (Resolver shared, loop-owned cache)
     → Adapter per backend → HealthPoller
     → Server(reactor, opts) (limits [orig §8]) + Pipeline(reactor deps)
     → signal install (util::signal unchanged API); reactor.add(
         wakeup_fd(), In, → drain machine start)                ← self-pipe
     → timers: tick (sweep + reap_idle + evict-drain + gauge push
       + health poller tick, --tick-interval); startup probes (t=0);
       shutdown drain (armed on stop)
     → Server::serve() (registers listen fd; instant)
     → banner: [oa §1.5] + one line `io-model: <backend> (ET)`
     → reactor.run()                                            ← main thread
     → join resolver thread → stop+join view thread → exit code
```

The old accept-loop/worker/ticker/poller threads simply do not appear.

## 2. Shutdown machine (loop-resident; replaces join-order bookkeeping)

States: `Running → Draining → Forcing → Exited`. Semantics MUST match the
shared `test_shutdown` ([../../llmp/modules/app-integration.md §3]:
"in-flight stream completes ≤ 30 s grace; queued waiters get 503") and
[../../llmp/llmp-spec.md §9]. On self-pipe event:
① `Server::stop()` (listen fd dropped — new conns refused by OS backlog /
immediately closed);
② `router.begin_shutdown()` + `Pipeline::abort_all`: **QUEUED tickets →
`cancel_ticket(id, Reject::Shutdown)` → 503** — and NOTHING else.
**IN-FLIGHT relays (`RelayingHead`/`RelayingBody`/`Flushing`) are NOT
aborted** (proxy.md §2/§3.3 rows 33–34, R10): they keep streaming;
new requests are refused 503 at `Inspecting` (row 11);
③ 30 s drain timer armed [orig §9];
④ when the RSM registry empties (all relays completed within grace) →
`Exited` — the normal, shared-contract path: in-flight streams finish
byte-exact;
⑤ **only at grace expiry** (`Forcing`): force-close every remaining
conn/op — in-flight relays are **truncated** (stream ends mid-body,
`upstream_failed=true`, record status 0, console `done` suppressed;
**NOT 503** — the response head was already sent, proxy.md §3.3 row 34);
sink buffers get `min(buffered drain, 1 s)` final flush; every force-close
goes through the §3.5 ticket-cancel path (no dangling state);
then `Exited`. View thread join last, logs `Shutdown` line [oa §1.6]. Exit
codes unchanged (0/2/3).

## 3. Signal handling

`util::signal` API unchanged: async-signal handler = store flag + single
`write()` to self-pipe. The self-pipe read end is a reactor fd (C21); the
loop's stop path reads and drains it. `Reactor::post()` is **never** used
from the handler (not async-signal-safe — llmp-spec §4.4-C.4).

## 4. fd budget — RLIMIT analysis vs the threaded variant

Per-connection fd usage is **identical** in both variants: 1 fd per TCP
connection (client-facing and backend), independent of threading. Delta is
control fds and memory:

```
need = max_clients + Σ(slots+2) + 8
  8 = epoll/kqueue fd (1) + post wake (eventfd 1 fd on Linux — a single
      fd, NOT a pair — or self-pipe 2 fds on macOS/BSD)
    + signal self-pipe (2) + stdio (3)
  → true need: 7 on Linux, 8 on BSD; the formula keeps the BSD-max 8
    (conservative, honest enumeration — audit P5 correction)
```

(the original formula's `+32` [orig §8] becomes `+8` with the components
enumerated; the `ensure_fd_budget` raise-toward-hard-limit procedure, WARN +
effective-`max_clients` reduction, and banner reporting are unchanged —
note the smaller constant slightly lowers the RLIMIT-tight threshold at
which `max_clients` starts being reduced; declared in llmp-spec §16-B7).
Memory: −(max_clients−1) thread stacks (≈ 1 GB virtual at defaults on
macOS, real RSS far less), −condvar/pthread overhead; +bounded relay
buffers (http.md §4). **Single-thread fd ceiling check:** one poll/epoll
set holds everything — the 1024 `select()` cap that motivated rejecting it
never applies here (http.md §2.2, README dec. 2).

## 5. Integration tests

The **[oa §3] scenario suite is a BEHAVIORAL CONTRACT run against this
binary** (subprocess CLI + wire assertions; per-variant driver shim, header
of §5 — llmp-spec §10/§17; scenario/assertions are one shared source of
truth, run unchanged against either binary):
`test_motivating_example` (incl. pinned choreography + both variants),
`test_concurrency_sweep`, `test_failure_topology` (incl. kill-during-queue
→ 429), `test_shutdown` (drain semantics per §2 — in-flight stream
COMPLETES within grace, queued get 503), `test_console_output`,
`test_backend_offline_cycle`, `test_wedged_backend` (probe-isolation e2e:
`--fail-hang` + accelerated `--probe-timeout`/`--health-interval`; other
backends' cadence holds, one `probe_iteration_overrun` WARN,
`oldest_lease_age_s`/`queued_oldest_age_s` move and return to 0 —
[../../llmp/modules/app-integration.md §3]), `test_opencode_shape`. This
suite passing green is the **primary proof of behavioral identity**
(llmp-spec §10/§16). Every leg additionally runs once with
`--io-model poll` (CI matrix, 00-infra §5). New reactor-specific scenarios:

- `test_fd_reuse_stale_event_e2e`: churn 5 k short connections (fd numbers
  recycle constantly) + one long queue with hangups; assert no
  cross-talk (response bodies match requests), no stale-event WARNs, fd
  count stable.
- `test_backpressure_e2e`: mockllama fast stream (`--speed 2000`) to a
  client reading 4 KiB/s; assert llmp RSS growth ≤ 2×`--relay-buf-high` +
  slack per connection, mockllama's generation stalls while its socket
  backpressures (state-file observable), resume → byte-exact completion,
  **no other client's TTFT degrades** beyond `test::latency()` slack —
  **scoped to clients on a DIFFERENT backend** (P10): the slow client holds
  its lease across the relay (identical product design in both variants),
  so same-backend peers legitimately queue behind it and are outside the
  containment claim (what is proved: the water-mark chain stays inside one
  connection + its own backend).
- `test_loop_stall_e2e` (debug builds): a checked-in slow-parse fixture
  (64 MiB body) interleaved with 10 small requests; assert
  `EvAlert{loop_stall}` appears once, all small requests complete, no
  5xx/timeout, and the loop recovers (status line keeps ticking).
- `test_accept_flood`: 2 k simultaneous connects, connect-burst vs
  `--max-clients 128`: over-cap get 503, accepted set served, no listen
  backlog stall (ET accept drain), **no `EMFILE` spin** — the accept loop
  tolerates `EMFILE/ENOBUFS/ECONNABORTED` per the http.md §3.2 rule (back off
  without spinning: stop the In-interest re-arm for one timer tick and
  retry; assert CPU stays flat during the flood).
- `test_dns_async`: backend URL given as `localhost` (named) vs
  `127.0.0.1` (numeric): with a scripted slow-resolver debug hook
  (`LLMP_TEST_DNS_DELAY_MS`), assert the loop serves other traffic during
  resolution (no TTFT coupling) and `--connect-timeout` still bounds
  DNS+connect.
- `test_queue_inf_client_close_no_leak` (**R5**, e2e mirror of
  `test_rsm_close_cancels_ticket`): `--queue-timeout inf`, slots full;
  client A queues, then A's conn dies by CLIENT-process exit (peer close);
  client B behind A in the FIFO must be admitted when the slot frees (no
  hogging), `/stats queue_depth` + `queued_oldest_age_s` return to 0, no fd
  growth, SIGTERM exits 0 (ASan clean).

## 6. CI deltas (README dec. 15)

- **TSan kept, scope narrowed** (it still covers the only real races:
  loop↔view L4, loop↔resolver R1):
  `status` suites, `reactor::test_post_from_thread`, `test_shutdown`,
  `test_concurrency_sweep`. The shared ticket-kernel suite is
  single-threaded (fake clock) and needs no TSan in this build — the
  threaded-only wrapper suite runs under TSan in the threaded repo only
  (core.md §5). 10 s watchdog convention retained.
- **New: loop-assert debug mode** (replaces `DEBUG_LOCK_ORDER` for the
  vanished locks): every CI debug run has `LLMP_ON_LOOP` affinity asserts +
  stale-handle-use asserts + a 5 s per-callback hard-bound abort active
  (http.md §2.8 companion; debug-only, zero release cost).
- **New: `--io-model poll` matrix leg** for every reactor/integration
  suite; mac CI covers kqueue natively + poll; ubuntu CI covers epoll +
  poll (00-infra §5).
- Definition-of-Done [oa §6] items 1–4 unchanged plus: reactor matrix green
  and the §5 new scenarios green on both platforms.

## 7. Agent Brief

You own `src/app/`, `tests/integration/`, `scripts/` (mockllama co-owned —
same CLI surface + wire behavior as the threaded tool, built here on the
poll `http`; §5). Treat the scenario suite — the **behavioral contract**
(scenarios + wire assertions, one shared source of truth) — as sacred: a
scenario that "needs its assertions adapted" for the poll variant is a
behavioral-delta discovery → stop, file it against llmp-spec §16, fix the
variant, not the test. Adapting the **driver transport shim** (how the test
speaks HTTP to the subprocess) is legitimate per-variant plumbing, never a
reason to touch a scenario's choreography or assertions (§5).

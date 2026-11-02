# llmp-poll — Event-Driven (Reactor) Variant of llmp

Specification for an **alternative implementation of llmp** that replaces the
thread-per-connection concurrency model of [../llmp/](../llmp/) with a
single-threaded **event-driven reactor** (epoll on Linux, kqueue on macOS/BSD,
`poll(2)` portable fallback). Everything the original spec defines **except the
concurrency architecture is inherited verbatim**: requirements, routing math,
§6.1 affinity canonicalization, §7.4 health state machine, §7.2 queueing rules,
§5.4 event bus, CLI surface, the zero-dependency C++20 rule, TDD-first
per-module process, and the testkit.

**Normativity rule:** [../llmp/llmp-spec.md](../llmp/llmp-spec.md) and its
module specs are normative for this variant **except** where a file in this set
explicitly restates or amends a section. Where this set is silent, the original
governs; where this set speaks, it wins. This set never modifies the original —
the original directory is read-only ground truth.

**Variant goal:** identical client- and operator-visible behavior (same CLI,
endpoints, routing decisions, events/status output, error codes, timing
semantics within the tolerances of llmp-spec §16) at a fraction of the thread
footprint, with fully deterministic state-machine testing (testkit FakeReactor).

**Target scale (normative, matching [../llmp/llmp-spec.md §1]):** initially a
single operator; target ~20 users and up to ~10 backends locally, worst-case
concurrent streams in the low hundreds. At that scale the threaded variant is
the lower-risk build; this variant's raison d'être is the **larger external
deployment** (hundreds–thousands of concurrent connections, many idle
keep-alive clients) that the threaded model explicitly defers — the
poll/reactor architecture is the sanctioned v2 migration for that driver
(../llmp README decision log #17).

## Document Map

| File | Contents | Relationship to original |
|---|---|---|
| [llmp-spec.md](llmp-spec.md) | Master delta spec: architecture, loop model, concurrency contract (analog of original §4.4), data-model deltas, communication-matrix deltas, CLI deltas, milestones delta, and the five analysis sections (§13 complexity ledger, §14 thread inventory, §15 lock delta, §16 behavioral deltas, §17 shared-contract reuse) | Restates original §4 + adds; references original §1–3, §6, §7.1–7.4, §8, §10–12 by relative path |
| [modules/00-infra.md](modules/00-infra.md) | Repo-layout deltas (reactor sources), testkit additions (**FakeReactor / event-injection harness**), build presets, CI deltas | Amends ../llmp/modules/00-infra.md |
| [modules/http.md](modules/http.md) | **Full rewrite of the transport**: non-blocking sockets, `Reactor` abstraction (epoll-ET / kqueue / poll fallback), server & client connection state machines, backpressure water marks, fd-generation counters, timer heap | Replaces ../llmp/modules/http.md |
| [modules/core.md](modules/core.md) | Deltas only: unchanged decision logic + the SHARED TICKET-KERNEL SUITE (runs unchanged in both variants, fake clock); `Router::acquire` → non-blocking `try_acquire`/TicketId/continuation; lock removal | Amends ../llmp/modules/core.md |
| [modules/status.md](modules/status.md) | Deltas: emission from the loop, gauge push replacing gauge pull, surviving locks, view-thread decision | Amends ../llmp/modules/status.md |
| [modules/llamacpp.md](modules/llamacpp.md) | Deltas: async health probes / erases as loop ops, timers via the loop timer facility | Amends ../llmp/modules/llamacpp.md |
| [modules/proxy.md](modules/proxy.md) | **Full rewrite**: the request pipeline as an explicit request state machine (states, the **normative legal-transition table** §3.3 with per-row named tests, cancellation paths + the close⇒ticket-cancel invariant, loop exception boundary, no-handler-ever-blocks rule, retry re-entry) | Replaces ../llmp/modules/proxy.md |
| [modules/app-integration.md](modules/app-integration.md) | Deltas: main-loop wiring, signal self-pipe, fd budget / RLIMIT analysis, reactor-specific integration tests, CI changes (TSan scope) | Amends ../llmp/modules/app-integration.md |
| — | `util` and `json` | **Unchanged**; `util` gains the Options fields behind the new flags (llmp-spec §5 + §11); `json` byte-for-byte identical |

Relative citations use the convention `[orig §6.1]` =
[../llmp/llmp-spec.md §6.1](../llmp/llmp-spec.md); from `modules/*.md` the path
is `../../llmp/...`.

## Decision Log (poll variant; extends the original log #1–17)

1. **Reactor replaces threads.** The `http` module owns a `Reactor` interface
   with epoll-ET (Linux), kqueue `EV_CLEAR` (macOS/BSD) and `poll(2)`
   (portable/CI) implementations. All socket I/O is non-blocking; all waits
   become registered events + timers. No worker threads exist.
2. **select() rejected** — FD_SETSIZE (1024) caps `--max-clients` below
   realistic ceilings, fd_set rebuild is O(nfd) per wakeup, and it is neither
   more portable than `poll(2)` (both POSIX) nor faster. Recorded so the
   question never reopens.
3. **`--io-model auto|epoll|kqueue|poll`** (default `auto`: epoll on Linux,
   kqueue on macOS/BSD) selects the reactor backend at startup; `poll` forces
   the portable fallback so CI exercises it on every platform. Explicit
   unsupported choices for a platform are config errors (exit 2), matching
   [orig §9] conventions; feeds `util::Options::io_model`.
4. **Event-generation counters are mandatory.** Every reactor registration is
   an `EventHandle{slot, generation}`; closing an fd increments the slot
   generation; events and timers carrying a stale handle are dropped, never
   delivered. This is the single mechanism that makes fd reuse safe
   (http.md §2.7).
5. **Timer facility: binary min-heap with lazy cancel**, not a timing wheel.
   Live timer count is bounded ≈ 2×(`--max-clients` + Σ(slots+2)) ≪ 4096 at
   default config; O(log n) insert/cancel with n this small beats the wheel's
   complexity on every axis (memory, code size, precision). The wheel is
   listed as a future swap point if timer counts ever grow ([orig §12] hook
   family).
6. **Thread inventory: exactly 3 threads** — 1 reactor loop (the main thread),
   1 status view thread, 1 DNS resolver thread. Every other original thread is
   eliminated (joined into loop timers/callbacks); justifications and the
   rejected alternatives (DNS pool, compute pool) are in llmp-spec §14.
7. **DNS policy:** blocking `getaddrinfo` **on the loop is prohibited**.
   Numeric literals resolve synchronously (`inet_pton`, provably non-blocking);
   named hosts go to the resolver thread over the reactor's thread-safe
   `post()` handoff, with the address cache living on the loop (60 s TTL,
   unchanged from [orig §8]) and the whole DNS+connect phase still bounded by
   `--connect-timeout`.
8. **Router acquires become non-blocking.** `acquire()` (condvar) is replaced
   by the SHARED ticket-first kernel — `try_acquire(req, timeout, done) →
   Lease | TicketId | Reject` plus an admission continuation fired exactly
   once when a release or health change admits the holder; `CancelFn` is
   replaced by `cancel_ticket(TicketId, Reject)` (llmp-spec §5, core.md §3;
   identical signature to [../llmp/modules/core.md §1], whose blocking
   `acquire()` is a threaded-build-only wrapper the poll build never compiles).
   The queueing **logic** (single ticket sequence, bound-owns-its-releases,
   warm refresh, §7.1/§7.2 math) is byte-for-byte unchanged. Test reuse is
   stated precisely: the shared ticket-kernel suite runs unchanged in both
   variants (fake clock); blocking-wrapper and transport tests are
   threaded-only; scenario/integration suite is a BEHAVIORAL contract run
   against either binary (core.md §5).
9. **Locks L1/L2/L3/L6/L7 vanish** (loop-owned data; debug builds assert
   loop-thread affinity); **L4 and L5 survive** (view thread); one new leaf
   lock **R1** (reactor cross-thread handoff queue). Full table: llmp-spec §15.
10. **Backpressure is explicit.** Per-connection, per-direction byte buffers
    with high/low water marks (`--relay-buf-high` 1 MiB / `--relay-buf-low`
    256 KiB). High water pauses the peer's read interest; the chain to
    llama.cpp holding a slot is TCP flow control — the same chain the threaded
    version used implicitly via a blocked writer (http.md §4, traced and
    compared there).
11. **Status gauges push instead of pull.** Loop-owned counters (`clients_active`,
    queue depth, bindings, erase counts) are pushed by the loop into
    `StatusModel` on every state-changing transition and on each tick; the
    view thread never calls into loop-owned code. The gauges-before-L4 rule
    [orig §4.4] becomes structurally unnecessary in this variant (kept as a
    regression test).
12. **CPU work (JSON parse, digest, scoring) stays on the loop.** At ≥300 MB/s
    parse [orig json §2] a default-capped 64 MiB body costs ≤ ~215 ms worst
    case, typical chat bodies sub-ms; a loop-stall detector
    (`--loop-stall-warn`, default 0.25 s) emits `EvAlert{loop_stall}`. The
    resulting head-of-line coupling for pathological bodies is the one real
    timing delta and is listed (llmp-spec §16) with its mitigation path.
13. **Shared code strategy:** the byte-shared surface is exactly the
    shared-seam manifest of [../llmp/modules/00-infra.md §1.1] — `json` (all),
    `util` (superset: additive fields only), the `status` event-schema headers
    + console/JSONL goldens + the pinned `/stats` field list, the `core`
    ticket-first kernel (minus the threaded-only `router_wait.cpp` holding
    blocking `acquire()`), and `<llmp/http/framing.hpp>` (head parser +
    chunked codec as pure byte-in/byte-out functions). A unified *blocking/async
    transport interface* is **rejected** (reasoning: llmp-spec §17) — the two
    variants share contracts and pure code, not a leaky abstraction. The poll
    reactor/SM sources (`reactor*.cpp`, server/client SMs, `request_sm.*`) are
    the divergence surface (llmp-spec §17).
14. **The view thread is kept** (not folded into the loop): writing to stderr
    can block on a flow-controlled terminal or a stalled pipe; that must never
    stall all connections. Decision recorded per the task's "decide and
    justify" requirement (status.md §4).
15. **CI:** TSan scope shrinks to loop↔view (L4) and loop↔resolver (R1) but is
    **kept**; a debug **loop-assert mode** (`LLMP_ON_LOOP` affinity asserts,
    aborts on any off-loop call into loop-owned state) is added; the shared
    ticket-kernel suite runs **unchanged in this build** (native, fake clock);
    the `acquire()` (`router_wait.cpp`) wrapper suite is threaded-only and runs in the
    threaded repo's CI, never here (core.md §5). `--io-model poll`
    CI matrix leg added.
16. **Shutdown semantics unchanged:** stop accept → 503 queued waiters → drain
    in-flight ≤ 30 s → force; exit codes 0/2/3 [orig §9]. Join order becomes
    loop-exits-itself → resolver → view last (so the console records its own
    retirement, as in the original).
17. **fd budget formula updated:** need = `max_clients + Σ(slots+2) + 8`
    control/aux — epoll/kqueue fd 1, post wake 1 (eventfd is ONE fd on
    Linux; self-pipe 2 on macOS/BSD → keep the max, 8), signal self-pipe 2,
    stdio 3 — versus the original's `+ 32`; the raise/`setrlimit` procedure and
    banner reporting are unchanged [orig §8]; the smaller constant slightly
    shifts the RLIMIT-tight `max_clients`-reduction threshold — declared
    (llmp-spec §16-B7) (app-integration §4).
18. **FakeReactor is a first-class TDD artifact**: an in-testkit
    event-injection/virtual-time reactor that lets the proxy request state
    machine, backpressure, and stale-event paths be tested deterministically
    with zero real fds — the poll variant's replacement for "spawn threads and
    hope the interleaving hits" (00-infra §3).
19. **Convergence repair batch (dual-variant audit follow-up, 2026-11-01;
    applied identically to the threaded set, ../llmp README #17):**
    (a) **Scale statement** added above (~20 users / ~10 backends now; larger
    external deployments are the v2/poll driver).
    (b) **Probe budget** — async probes use the shared `--probe-timeout` flag
    (default 5 s) bounding the ENTIRE probe transaction per backend on
    dedicated non-pooled connections; the claim that the threaded probe is
    bounded by 600 s was WRONG (600 s is the non-stream *request* read
    timeout, [../llmp/llmp-spec.md §8]) — corrected in llamacpp.md §1; the
    shared `EvAlert{probe_iteration_overrun}` code fires when probe
    scheduling slips past `--health-interval`, once per transition.
    (c) **Ticket API aligned** to the shared kernel shape (`TicketId`,
    `timeout` arg, `cancel_ticket(id, why)`, `expire_ticket(id)`; §5, core.md
    §3); poll never compiles the blocking `acquire()` wrapper.
    (d) **Queued-idle rule** — queued conns get NO idle timer
    (`--client-idle-timeout` suspended while queue-waiting; http.md §3.2,
    §6).
    (e) **Close ⇒ ticket-cancel invariant** — every client-Conn destruction
    path cancels its outstanding TicketId before fd close (proxy.md §3.5).
    (f) **Loop exception boundary** — try/catch at every dispatch site →
    `EvAlert{loop_exception}` + abort the affected request + keep running
    (http.md §2.9, proxy.md §5.1).
    (g) **Normative transition TABLE** authored in proxy.md §3.3 (the ASCII
    diagram demoted to informative); state count pinned at **13**; `Flushing`
    = final flush only (water-mark parking stays inside `RelayingBody` as a
    flag, not a state).
    (h) **Admission-pass re-entrancy** — outcomes collected per pass, fired
    after the pass via `post()`, never re-entered into Router (core.md §2).
    (i) **`/stats` golden** — `bp_pauses` REMOVED (poll-only fields break the
    shared exact-field golden); water-mark telemetry moves to
    `EvAlert{bp_stall}` + debug log (status.md §3, §16-B2).
    (j) **Shutdown drain parity** — `abort_all` 503s QUEUED tickets only;
    in-flight relays drain ≤ 30 s grace, force-abort (truncated, no 503 —
    head already sent) only at expiry (proxy.md §2, app-integration §2).
    (k) **Shared-suite wording** standardized (see decision 8).
    (l) **EvAlert codes** — shared enum [../llmp/llmp-spec.md §5.4]; poll
    producers: `loop_stall`, `loop_exception`, `bp_stall` + shared
    `probe_iteration_overrun`.
20. **Re-audit repair batch (fresh-eyes pass over decision 19 itself,
    2026-11-01; H1–H3 / M4–M11 / L1–L12 all applied):** `Reject::BoundFull`
    added (policy `reject` now representable — §5 C3, core.md §3, proxy.md
    row 9); `Gauges` gains per-backend `live` gauges + one-time
    `StatusModel::init_backends` static push (single Snapshot fill path,
    status.md §3); `get_unpooled` added so control-plane GETs are
    expressible (http.md §5.1, llamacpp.md §1); transition table gains rows
    40–41 (shutdown in HeadReading/BodyReading/Flushing) and rows 19/27 now
    route through Completing bookkeeping (§3.1 law reconciled); phantom
    `--shutdown` flag reference removed (fixed 30 s grace); water-mark
    citations fixed (`RelayingBody[bp_parked]`); stale B2 EvAlert
    parenthetical updated; shared framing test renamed `test_framing`;
    `../llmp/` link depths corrected in modules/; decision-log header now
    says #1–17.
21. **Session-header removal + posture alignment (follows threaded README
    #19):** identity is prefix-digest only — [orig §6.4] rewritten ("no
    client-supplied identity"), `--session-header` and `Options.session_header`
    gone, `SessionKey` loses its `Source` enum, `EvSessionBound` reasons are
    `prefix|load|spill`; `test_session_header` → `test_no_client_identity`
    (proxy.md test list). MIT / fresh-git / Ubuntu-best-effort / no-ANSI-
    unless-isatty / llama-ref-pin postures inherited from the threaded set;
    this variant's §16 non-delta list is unaffected (no behavioral delta was
    introduced — both variants lose the header together).

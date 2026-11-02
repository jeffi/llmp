# llmp threaded vs. llmp-poll — Independent Comparison Report

Reviewer: senior C++ systems architect, fresh eyes, zero prior context. Read-only
pass over both spec sets, 2026-11-01.

**Citation convention.** `[tp §n]` = `../llmp/llmp-spec.md`; `[tp/x §n]` =
`../llmp/modules/x.md`; `[pp §n]` = `llmp-poll/llmp-spec.md`; `[pp/x §n]` =
`llmp-poll/modules/x.md`. All files in both directories were read in full
(the threaded `.html` files are pandoc renderings of the `.md` sources, not
divergent content).

**Bottom line up front.** The poll spec is unusually good reactor design prose —
its §13 ledger, FakeReactor doctrine, and water-mark trace are genuinely
rigorous — but it is unaudited and it shows: its central reuse claims (§17)
oversell what is actually byte-shareable, its "exhaustive" behavioral-delta
table (§16) is already violated three times by its own documents, and its
normative artifact for the hardest component — the proxy transition *table* —
is referenced but does not exist. At the stated target scale (tens of
connections) the threaded variant's costs are irrelevant and its correctness
argument is dramatically easier to hand to independent per-module agents.
Recommendation: **ship threaded v1; keep the poll spec as a v2 migration with
the five shared-seam preconditions from §2 adopted now** (§6).

---

## 1. Behavioral equivalence audit

### 1.1 What was verified as preserved

The poll variant inherits, and in most cases demonstrably pins, the externally
observable surface:

| Surface | Verdict | Where pinned |
|---|---|---|
| CLI flags, values, defaults, exit codes 0/2/3, `--version` | preserved; additive flags only | [pp §11], [pp README dec. 3]; [tp §9] |
| Endpoints, methods, 405/414/431/413/400/401/404, 429+`Retry-After: 1`, 503 taxonomy, OpenAI-shaped bodies | preserved; `classify`/`parse_body`/`translate_reject` declared shared pure files | [pp/proxy §1, §2 steps]; [tp/proxy §1–2] |
| Relay-preservation invariant (status/body/non-hop-by-hop headers verbatim, llmp's own framing) | preserved by shared framing layer + SM pins | [pp/http §1, §3.2]; [tp §8] |
| Routing math, motivating trace, warm penalty/refresh, tie-breaks, `exclude` on every wake | preserved as rules | [pp/core §1]; [tp/core §1–2; tp §7.1] |
| Queueing rules: single ticket sequence, bound-owns-its-releases, head-of-queue no-barging, Spill→global-FIFO fallback, all-down grace from `last_ok` | preserved as rules | [pp/core §1, §3]; [tp §7.2, tp/core §2] |
| Health state machine (Unknown-not-candidate, immediate-Unhealthy, dual cadence, evict-on-down, cold rejoin) | preserved as rules | [pp/core §1]; [tp §7.4] |
| Event schema / JSONL stderr identity / console goldens | preserved; one additive `EvAlert{loop_stall}` code, one additive `/stats` gauge (but see D2) | [pp/status §1]; [tp/status §3] |
| Timeouts (idle 3600 s bound-silence, connect 5 s DNS-included, 600 s non-stream, no stream read timeout) | preserved by timers instead of blocked threads | [pp/http §6 ledger]; [tp §8] |
| Shutdown: stop accept → 503 queued → drain ≤ 30 s → force | preserved *intended*; text contradicts it (D3) | [pp/app §2]; [tp §9] |
| `--max-clients` over-cap → accept+minimal 503; DNS cache 60 s, IPv4-first, `ConnectDns` path | preserved | [pp/http §3.2, §5.6]; [tp §8] |

### 1.2 Drifts found (ordered by severity)

**D1 — Health-probe read bound changes from ~600 s to fixed 5 s (undeclared).**
[pp/llamacpp §1] caps async health reads at "a fixed 5 s … same as the threaded
probe's implicit blocking-read bound." That characterization is wrong: the
threaded probe rides the shared `http::Client` with the non-stream read timeout
of **600 s** [tp §8; tp/http §2 `nonstream_read_timeout`]. For a *wedged but
still-listening* backend with no in-flight requests, threaded detection takes
up to 600 s; poll detection takes 5 s. Same for `refresh_models`/`erase` calls.
This is a client- and operator-visible timing delta (when traffic starts
avoiding a backend) and it is not in [pp §16].

**D2 — `bp_pauses` in `/stats` breaks the shared exact-field golden (internal
contradiction).** [pp §16-B2] and [pp/http §4] add `bp_pauses` to per-live-
request `/stats` entries. [tp §5.3] pins the `/stats` field list as one the
test "asserts **exactly** this" [tp/status §5], and it has no per-live-request
entries at all (live t/s surfaces only as per-backend `tps_now`). [pp/status §3]
simultaneously claims "`/stats` … identical JSON, pinned by shared
`test_render_stats`" [pp §17 lists it as unchanged]. All three cannot be true.
Either the shared test is not unchanged, or `/stats` differs between variants —
a §16 violation either way.

**D3 — `abort_all` contradicts the shared drain semantics (internal
contradiction).** [pp/proxy §2]: `abort_all` "cancel tickets, **abort relays
503**". [tp §9] and the shared, "sacred" [pp/app §7] `test_shutdown` require
in-flight streams to **complete** within the 30 s grace; [pp/app §2] step ②
grants 503 to *queued* only and step ③ drains; [pp/proxy §3.4] shutdown row for
`RelayingBody` says "finish flush ≤ grace else force-close" (drain, not abort).
The one-line API description of `abort_all` is irreconcilable with the rest of
its own spec set. An agent implementing `Pipeline::abort_all` literally fails
the integration gate.

**D4 — 5 s negative DNS cache (undeclared).** [pp/http §5.6] adds negative
caching; threaded re-resolves per connect attempt [tp §8]. Outcomes converge
via the health state machine (unhealthy → 60 s re-probe dominates), so it is
practically invisible — but [pp §16] says "no other differences are permitted,"
and this one exists and is not listed.

**D5 — Idle timer fires against a *queued* client (undeclared, exotic).**
[pp/http §6 ledger] re-arms the 3600 s idle timer "every received byte" per
connection — so a silent client parked in `Queued` is closed at 3600 s. The
threaded worker blocked in `acquire()` is not in its read-poll, so the
threaded idle timeout never fires while queued [tp §8 vs tp/http §2]. Reachable
only with `--queue-timeout inf`; and see P3 for the ticket-leak consequence.

**D6 — Timeout-vs-release tie-break at the exact deadline.** Threaded resolves
it by OS scheduling between notify and slice re-check; poll resolves it by
event order inside one iteration, pinned only at unit level [pp/core §6
`test_ticket_lifecycle`]. [pp §16-B4] declares the *latency* change but not
that the 429-vs-admit outcome at the boundary is now determined by an in-loop
ordering that the spec never defines (P8). Same class of race exists threaded,
so: tolerable, but it should be in the table.

**D7 — Cosmetic/declared:** banner `io-model` line and `--help` variant note
[B2]; fd-budget `+32`→`+8` [pp/app §4], which slightly shifts the
RLIMIT-tight `max_clients`-reduction threshold and the banner text (B7 mentions
fd counts, not the threshold shift).

**D8 — Not observable:** queued-hangup outcome (threaded `Reject::Shutdown` →
503 into a dead socket; poll silent `Done`) — both write to nobody.

### 1.3 Is §16 honest and complete?

**Honest in intent, incomplete in fact.** B1 (head-of-line CPU coupling) is the
big one and it is *not* buried — it is declared with numbers, a mitigation, an
observability hook, and its off-load point named [pp §16-B1, §18]. B3 (faster
hangup), B5 (≤1 ms timer slop), B6 (pushed gauges), B8 (`probe_hangup` removal)
are accurate as far as they go. But the table is not "exhaustive": D1, D4, D5,
D6 are missing, and its closing gate ("anything discovered in implementation is
a spec bug") has already been violated inside the spec set itself twice (D2,
D3). Note the mutual inconsistency with §17: if the unmodified integration
suite is the identity proof, D2 and D3 mean the suite **cannot pass as written**
(`test_render_stats` and `test_shutdown` would catch them). The delta table's
spirit is right; it needs the audit pass threaded had, not author optimism.

---

## 2. Reuse-claim verification (critical)

[pp §17] claims byte-for-byte sharing of `json`, `util` (superset), the status
event schema + goldens, **all `core` logic**, the `http` pure layer, and
"the entire `tools/mockllama`, all `tests/integration/` scenario sources," with
the core unit tests passing "unchanged." Verdicts against the actual text:

| Claim [pp §17] | Verdict | Evidence |
|---|---|---|
| `json` identical, tests shared | **True** | Pure module, no API change [tp/json §1; pp §17] |
| `util` superset, tests shared | **True** | 4 additive fields/flags + `loop_assert.hpp` [pp §5; pp/00-infra §1] |
| `http` pure layer (message/framing/SSE) identical | **True, with a threaded-side edit** | Framing must be *lifted* out of threaded internals [pp/http §1] — small, acknowledged |
| Status event schema / goldens shared | **Mostly true** | `model.hpp` gains `update_gauges`/`Gauges` [pp/status §3] (not byte-identical); `test_render_stats` collides with `bp_pauses` (D2) |
| **`core` all logic = same files in both builds** | **Not true of the threaded spec as written; achievable only via a refactor the threaded set never adopted** | Threaded [tp/core §2] *pins* `std::mutex`+one `cv_any_`+predicate-slice waits **inside** `acquire`. Poll core has no lock and asserts loop affinity [pp/core §2]. A single shared queue implementation requires the threaded `Router::acquire` to become `try_acquire` + condvar wait-until-AdmitFn [pp/core §5] — a re-architecture of a read-only spec that neither set records as an amendment. It is also behaviorally non-trivial in the threaded world: `AdmitFn` fires on the *releasing* thread [pp §5], so a blocked worker cannot use it directly; only the `blocking_acquire` shim bridges this. Feasible — but it is a new shared design, not an existing shared file. |
| **Core unit tests "pass unchanged, byte-for-byte"** | **False as stated; true only for the non-queueing tests** | See analysis below |
| `mockllama` unchanged | **False byte-wise; true behaviorally** | mockllama is built on `llmp_http` [tp/app §2]. Poll changes `Server::Handler` to `(shared_ptr<RequestCtx>, Sink&)`, makes `serve()` instant, and deletes blocking `Client::post` [pp/http §3.1, §5.1]. Its server/control-port wiring cannot be the same source. [pp/app §5] itself concedes "in this repo it builds on the poll `http`" — contradicting "entire tools/mockllama … unmodified" in [pp §17]. |
| Integration scenario sources unmodified | **True only for subprocess/CLI assertions; the test drivers need transport** | Scenario tests drive llmp over HTTP [tp/app §3]; the driver code itself uses `http::Client`, whose blocking surface does not exist in the poll build. Neither spec mentions the driver-shim problem. The suite is portable as a *black-box contract*; it is not portable as *source files*. |
| No unified transport interface (rejected) | **Right call** | Reasoning (a)–(c) [pp §17] is sound: a maybe-async seam would force callbacks onto threaded or futures-onto-loop (the one prohibited thing). |
| "Only `src/http` (transport half), `src/proxy` orchestration, and gauge plumbing exist twice" | **Understated** | `llamacpp` is a third duplication (entire `Adapter`/`HealthPoller` I/O surface rewritten to `*_async` [pp/llamacpp §1]; only `select_erase_targets` is shared), plus `mockllama` and the integration drivers. |

### 2.1 Do the original core tests actually pass unchanged?

Read against [tp/core §3] test-by-test:

- `test_digest`, `test_affinity`, `test_policy`, `test_health_states`: **yes** —
  pure APIs, no queue waits, fake clock. [pp/core §1] lists these honestly.
- `test_router_motivating`: the 8-step trace never blocks (every step has a
  free candidate; step 5's jaguar has `active<slots` [tp §7.1]). Under
  `try_acquire` every call returns `Lease` immediately. But `std::get<Lease>(
  acquire(...))` → `std::get<Lease>(try_acquire(...))` is an edit, not identity —
  "literally the same file" [pp/core §5] holds only via an `acquire`-named shim.
- **`test_router_queue`: no.** It is written in blocked-call style with two
  actors per case: a waiter parked in `acquire` and an actor releasing leases /
  flipping `CancelFn` / advancing the fake clock, asserting "QueueTimeout at
  exact fake time," "bound waiter gets the release," "spill-with-no-candidate
  admitted on next any-backend release" [tp/core §3]. Under the ticket API each
  wait becomes event injection (`Ticket` handle → fire `expire_ticket` /
  `cancel_ticket` / `release` in an asserted in-iteration order → record
  `AdmitFn` outcomes). Same *scenarios and assertions*, structurally different
  test code. The poll set itself cannot keep its story straight: [pp/core §1]'s
  unchanged list **omits** `test_router_queue`; [pp/core §5] claims it "runs
  unchanged"; [pp/core §6] lists `cancel_hangup` as a delta while §5's
  parenthetical — "now calls `cancel_ticket` where it used to flip the
  `CancelFn`" — describes exactly the edit that makes it not-unchanged. Three
  mutually inconsistent lists in one 155-line file.
- `test_lease`: "release notifies waiters" must become an AdmitFn-recording
  assertion; small rewrite.

**Verdict:** "same unit tests pass in both worlds" is **marketing in its
byte-for-byte form, and salvageable in substance**: a *new* shared test suite
written ticket-first (plus `blocking_acquire` [pp/core §5]) would give genuine
parity — but that means the threaded spec's frozen §3 tests and §4.4 wait
protocol must be reissued. As of today the claim is false relative to both
baselines, because the shared suite it refers to does not exist and the
threaded variant is not ticket-based.

### 2.2 Does the state machine leak into proxy/core?

Yes, by design and unavoidably: `Ticket`/`AdmitFn` reshape core's public API,
and proxy is *entirely* the state machine [pp/proxy §3]. The proposed seam is
therefore correctly **not** a transport interface; the seam that actually buys
identity is (i) `json` + `framing`, (ii) the status event schema, and (iii) a
**core admission kernel** expressed ticket-first with the threaded `acquire`
demoted to a wrapper. That kernel is the one thing worth mandating across both
variants today (§6); everything else in §17 either already holds (pure code) or
should be restated as "behavioral contract, per-variant source."

---

## 3. Implementation effort & risk

### 3.1 Relative effort per module (threaded = 1.0, competent C++ implementer, spec-as-written)

| Module | Threaded | Poll | Driver of difference |
|---|---|---|---|
| util | 1.0 | 1.05 | +4 flags, `loop_assert.hpp` [pp §5] |
| json | 1.0 | 1.0 | identical [pp §17] |
| status | 1.0 | 0.95 | drop gauge-pull protocol, add push; goldens shared |
| http | 1.0 (already "the largest single module" [tp/http §1]) | **2.0–2.5** | three reactor backends + timer heap w/ lazy cancel + generation tables + R1 handoff/wake + server SM (9 states) + client SM (connect/write/relay/pool-pending) + `ConnBuf` water marks + resolver thread + co-owning FakeReactor [pp/http §2–6] |
| core | 1.0 | 1.05 | same math; tickets, worklist, exactly-once AdmitFn, no locks |
| llamacpp | 1.0 | 1.1 | `*_async` ops + one-in-flight guards [pp/llamacpp §1] |
| proxy | 0.8 (a thin sequential function) | **1.5–2.0** | RSM × event taxonomy × cancellation matrix × retry re-entry × watermark wiring, **against a transition table that the spec references but does not contain** (P1) |
| app + integration | 1.0 | 1.3 | drain machine, io-model CI matrix, 5 new reactor scenarios [pp/app §2, §5] |
| **Total** | **≈ 6.8** | **≈ 9–10** | **≈ +35–45%, concentrated in exactly the two modules where correctness is hardest** |

The shared pure layer (json/framing/status schema) trims the threaded delta by
maybe 0.3 units; the reactor and RSM dominate. This matches the poll spec's own
§13 ledger honestly — complexity *did* move somewhere, and §13 names the place.

### 3.2 Bug-class exposure

| Class | Threaded | Poll |
|---|---|---|
| Data races / deadlock / lost wakeup | **High inherent exposure, heavily mitigated**: L1–L7 inventory, single legal nesting L3→{L4,L6}, gauges-before-L4 (an AB-BA found and closed at design time), `notify_all`-inside-lock, TSan preset + `DEBUG_LOCK_ORDER` [tp §4.4]. The class is broad but *checked and tool-covered*. | Near-zero for data races (loop-owned state) — **but TSan then has nothing to catch, and the dominant poll failure modes are logical, not racy**: no sanitizer finds a missing transition. |
| Stale fd events / fd reuse cross-talk | N/A (fd owned by one thread) | The signature reactor bug. Mitigation is right (mandatory `EventHandle{slot,gen}`, drop-before-close, debug assert-on-use [pp/http §2.7]) but the discipline must be honored in **every** SM at **every** dereference; one missed revalidation = cross-client data leak. |
| State-machine transition gaps | Weak exposure: the pipeline is linear code; a missed branch is visible in one function | **Primary exposure.** The normative table is missing (P1); §3.3's diagram self-conflicts (Flushing as both bp-parking and final flush); "every state accepts `ev_upstream_error`" is nonsensical pre-connection. |
| Partial writes / resume | Trivial: blocking loop [tp/http §3] | Real: Out-interest toggling, resume-recheck-kernel-buffer, interleaved head/body/framing on both directions [pp/http §2.4, §3.2, §5.3] |
| Water-mark edges | N/A | Hysteresis boundary, pause parked without lease-progress, resume-lost (spec calls the fix out once, good), plus unsatisfiable test (P10) |
| Loop-stall amplification / one-thread-falls-all | Weak: a stuck worker harms one connection; handler exceptions → 500 per-conn [tp/http §2] | **Severe**: any accidental blocking call, O(n) slip, or thrown exception is global; the stall *detector* cannot fire while the loop is blocked (P7) and exceptions are unaddressed (P4). |
| Re-entrancy / call-stack depth | None | Admission pass → proxy continuation → `connect`/`post_stream` synchronously inside a `Lease` dtor, worklist drains, cancel/expire inside a pass unspecified (P2) |
| Pool/thread sizing | Bounded pool, over-cap 503, stacks ≈1 GB virtual at default `--max-clients 128` — all fine at target scale | N/A threads; new: `EMFILE` during accept drain unhandled (P5), lazy-cancel timer accumulation |
| Timing flakiness in CI | Real: wall-clock condvar tests (see T3) | Mostly gone for core/proxy (virtual time); real-socket tests remain for the backends themselves |

### 3.3 Agent-per-module implementability (the workflow that matters here)

The project hands each module + spec to an independent agent that cannot see
the others' code [tp README; pp README]. Two structural facts decide it:

1. **Self-contained vs. delta-only specs.** Every threaded module spec is one
   complete file. Six of the eight poll module specs are deltas that require
   reading 2–4 documents across two directories and resolving which wins
   ("where this set speaks, it wins" [pp README]) — and the sets currently
   contain live contradictions (D2/D3, core §1/§5/§6) for the agent to
   adjudicate. Blind agents do not adjudicate; they pick one reading and ship.
2. **Locality of correctness.** Threaded per-request correctness is local to
   one call stack; cross-module seams are *blocking signatures* that are
   trivial to stub, and seam mistakes surface as TSan reports or hangs — loud.
   Poll correctness is *global*: RSM correctness depends on http SM behavior +
   reactor generation/drain semantics + core pass re-entrancy — three modules
   co-designed by three blind agents, joined by exactly the contracts
   (AdmitFn exactly-once, generation revalidation, drain rule, watermark cb
   ordering) that the spec has not yet pinned completely.

**Headless testability** is the poll variant's genuine win, and it is real:
FakeReactor virtual time + event injection is strictly better for core's
queueing tests than the threaded plan, whose "QueueTimeout at exact fake
time" [tp/core §3] is honestly not implementable against a real `wait_for`
(T3). But FakeReactor cannot reproduce kernel edge semantics (an ET
missed-wakeup bug passes the fake and fails in production), so both variants
still need real-socket http tests — the poll variant just adds a false sense of
coverage if the fake is treated as the oracle for the reactor itself.

**Verdict §3:** the threaded spec is materially more likely to be implemented
*correctly* by independent agents; the poll spec is more likely to be
implemented *quickly at the unit level* and slowly at the seams, and it needs
its missing table + contradiction fixes before any agent should be pointed at
it.

---

## 4. Operational characteristics at ACTUAL target scale

Target: tens of concurrent agents, tens of backends, SSE, one 64 GB box
[tp §1; task statement]. Honest accounting:

### 4.1 Does the threaded cost even matter here?

No. 128 worker threads (default cap) at macOS/Linux default stacks ≈ 1 GB
*virtual*, single-digit MB RSS (touched pages only). A blocked thread burns no
CPU; per-request context switches are the same order as reactor wakeups.
llmp's own cost is <1% of box time next to llama.cpp inference either way.
The poll variant's headline win at this scale is architectural elegance, not
measurable ops. The poll spec itself mostly concedes this (its stated goal is
"fraction of the thread footprint" [pp README], not throughput) — except where
its marketing voice drifts ("strictly faster", B3/B4, which fix µs-scale
non-problems at target load).

### 4.2 Where poll measurably wins

- **Connection-count headroom:** threaded hits scheduler/stack trouble in the
  thousands of concurrent conns; the reactor handles tens of thousands. Real —
  and orthogonal to the stated target (default `--max-clients 128` [tp §5.1]).
- **Admission/wake path:** synchronous admission inside `release()` removes
  condvar wake jitter [pp §16-B4]; µs-scale.
- **Health-probe isolation:** async probes fix a *genuine threaded defect*
  (T1: one wedged-listening backend stalls the whole poller for up to 600 s).
  This is the one place the challenger is more correct than the audited
  incumbent.
- **Hangup detection:** event-driven vs ≤250 ms slice [pp §16-B3]; real, small.

### 4.3 Where poll can lose at this scale

- **Memory per conn is worse, not better, in the worst case.** Threaded parks
  a slow-client relay in *kernel* socket buffers (fixed-size) + a 30–60 KB
  parked thread. Poll parks up to `2×relay_buf_high ≈ 2.2 MiB` of userspace
  `ConnBuf` per slow relay [pp/http §4], with a stated theoretical worst case
  ≈280 MiB at defaults. At tens of conns both are noise; at hundreds of slow
  clients threaded is the leaner design unless the water marks are tuned down.
- **Single-request latency under mixed load (B1):** one 64 MiB body ≈ ≤215 ms
  full loop stop [pp §16-B1] delays every other stream's bytes; threaded
  isolates that cost to the uploading worker. Multimodal 64 MiB uploads are an
  *explicit v1 use case* (the default `--max-body-bytes` exists for them
  [tp §8]) — so the exact input class B1 models is in scope.
- **Failure isolation:** threaded wraps the handler → 500 per connection,
  never crashes [tp/http §2]; a stuck worker degrades one conn. Poll has no
  specified exception boundary on the loop (P4) and a stuck callback
  degrades all conns, with the stall detector blind while blocked (P7).
- **Console/DNS handoffs:** one `post()` round-trip per named-backend connect
  (sub-ms, 60 s cached, numeric fast path) and the retained view thread
  [pp §14] — negligible, not a real loss.
- **Backpressure coupling slow client → backend slot:** identical in both
  variants (the lease is held across relay in both; poll's own trace proves the
  chain matches [pp/http §4]). This is a product decision (lease-during-relay),
  not a variant delta. Credit where due: this trace is the strongest analysis
  in the poll set.

### 4.4 Debuggability, blast radius, sanitizer provability

- **gdb:** threaded gives `info threads` = live request inventory; one
  backtrace = one request's whole truth (blocked in `recv`? in `acquire`?).
  Poll gives "the loop is in callback #N"; request state requires walking the
  RSM registry and slot/generation tables — core-dump archaeology — and no
  debug-dump tooling is planned in either spec. For a single-maintainer
  homelab binary this asymmetry is significant.
- **Crash blast radius:** equal for segfaults (single process either way);
  *liveliness* blast radius strongly favors threaded (above). Debug-mode 5 s
  callback abort [pp §4.4-C.6] turns a stall into a crash — arguably better
  than silent freeze, but only in debug.
- **Proving "no leaks / no UB":** ASan/UBSan equally applicable both ways
  (fd-leak tests exist in both [tp/http §4; pp/http §7]). TSan: threaded has
  7 locks + atomics — a real surface, but with pinned suites and lock-order
  instrumentation already specified [tp §4.4]. Poll shrinks TSan to L4/R1
  [pp/app §6] — fewer races *possible*, but the failure modes that remain
  (transition gaps, ordering, stale handles) are exactly the ones no sanitizer
  sees; their proof rests on the transition matrix, which is the artifact
  currently missing (P1). Net: threaded's risks are provable with the tools
  planned; poll's dominant risks are provable only with a complete normative
  table + FakeReactor matrix that does not yet exist in enforceable form.

---

## 5. Audit-freshness bias check — independent hunt

### 5.1 New substantive holes in the POLL spec (unaudited; none of these are in its own text as open issues)

**P1 (critical) — The normative transition table does not exist; the state
count contradicts itself.** [pp/proxy §3.3]: "Legal-transition table pins the
diagram" — no table follows; the gate for M4 is "full transition coverage"
[pp §12], and [pp/proxy §7] declares "the diagram is normative." The diagram
itself self-conflicts: `Flushing` appears both inside the backpressure parking
cycle ("RelayingBody ⇄ Flushing … bp high pauses upstream") and as the final
post-`finish()` flush, while §3.1 says watermark parking *stays in*
`RelayingBody` ("RelayingBody parks, no upstream reads"); the
`RelayingHead→RelayingBody` edge is implicit; the `Queued` re-admit edge ("re-
enter the relay column") does not say whether it re-enters at `DnsResolving`
or `UpstreamConnecting` (matters for timer arming). The enum has **13** states
[pp §5]; `test_rsm_transitions` asserts "across all **14** states" [pp/proxy
§6]. Also [pp/proxy §3.3]: "**every** state accepts … `ev_upstream_error`
(post-head)" is not a well-formed event in `Accepted/Inspecting/Queued`, where
no upstream exists. An implementing agent must invent the table the tests are
supposed to walk — precisely the divergence independent agents produce.

**P2 (high) — `AdmitFn` re-entrancy is half-specified.** [pp/core §2] forbids
recursive admission (`assert(admit_nesting_depth == 0)`) and prescribes a
worklist for continuations that *queue* new tickets. Unspecified: (a)
`cancel_ticket`/`expire_ticket` **called from inside a continuation** (does it
run a nested pass → assert, or silently skip a pass someone needs?); (b)
shutdown `abort_all` iterating and cancelling tickets while an `admit_round`
is mid-flight; (c) a ticket already admitted-with-Lease *pending in the
worklist* whose continuation cancels a sibling — the Lease exists but the
smoking gun ("no lost Leases", [pp/proxy §3.4]) has no ordering rule here;
(d) queue-container mutation during `admit_round` iteration (classic C++
invalidation trap) has no data-structure note. This is the poll design's most
subtle invariant and the spec stops one sentence short of it.

**P3 (high) — A `Queued` ticket when its Conn dies via any path other than
peer EOF is left dangling.** Peer EOF/HUP is handled (`hangup_cb →
cancel_ticket`). But the `Sink` is documented "valid until `finish()` **or
client gone**" [pp/http §3.1], and the idle timer can close a queued, silent
connection at 3600 s (D5) — an llmp-initiated close that is neither EOF nor
HUP; no rule says the conn SM fires `hangup_cb` on *its own* close. With
`--queue-timeout inf` [tp §7.2 — an explicitly supported config] the ticket
(plus its `EvQueue` depth accounting) dangles until shutdown. The analogous
"queued-client hangup detection" hole was explicitly found and fixed in the
threaded audits [tp README #15]; its poll successor is unenumerated.

**P4 (high) — No exception-safety boundary anywhere on the loop.** Threaded
pins "Handler throwing → 500 + log (never crash the process)" [tp/http §2].
Poll never says who catches an exception escaping an RSM/SM/timer callback —
and there is no thread boundary to die on politely: an escape unwinds through
`Reactor::run()` and kills every connection. `json::parse` is exception-free
[tp/json §2], but `std::bad_alloc`, `std::get` on the wrong alternative, and
empty-`std::function` calls all exist. Needs a catch-at-dispatch rule
(500 + close + continue loop) in [pp/http §2/§3] before implementation.

**P5 (medium) — fd budget vs. the accept-flood policy.** `need = max_clients +
Σ(slots+2) + 8` [pp/app §4; pp README dec. 17] mis-enumerates its own
components on Linux (eventfd is **1** fd, not a 2-fd "wake pair") — and more
importantly the over-cap policy is *accept, then 503, then close* [pp/http
§3.2], which consumes real fds for connections the budget formula excludes;
`test_accept_flood` deliberately opens 2 k conns against a 128 budget [pp/app
§5]. `EMFILE` returned inside the ET accept-drain loop (spurious-wakeup spin
risk) is unhandled by any text. Neither spec covers EMFILE-on-accept; poll's
policy makes it more reachable.

**P6 (medium) — `/stats` rendering changes hands but the MVC contract claims
identity.** Threaded's View trio — console, JSONL, **StatsView** — renders on
the view thread off `snapshot()` [tp/status §1]. Poll forbids the view thread
from calling loop-owned code [pp §4.4-C.5] and moves `/stats` rendering onto
the loop [pp/status §3], i.e., a *new synchronous cross-thread request path*
(view→loop) that does not exist and is not specified; if instead the loop
serves `/stats` directly, then the "same snapshot() is the only read path"
MVC property [tp/status §4] is amended without being declared (the §1
inheritance table marks §5.4 "unchanged, byte-for-byte").

**P7 (medium) — The stall detector cannot detect the failure it exists for.**
[pp/http §2.8] times callbacks *after* they return: a single accidentally
blocking call (a stray `getaddrinfo`, a blocking `write`) emits
`EvAlert{loop_stall}` only once the block *ends*. The only live detection is
the debug-only 5 s abort [pp §4.4-C.6]. In release, the promised 250 ms
visibility becomes "the loop froze; the alert arrived when it thawed." Worth
a watchdog note (timerfd/self-monitoring thread) or honest scoping in §16-B1.

**P8 (medium) — In-iteration event ordering is undefined exactly where
outcomes depend on it.** [pp/http §2.6] pins posts-after-(fd-events-and-timers)
but never orders fd events vs. timers within one iteration; `test_timer_heap`
pins timer-vs-timer FIFO only. Yet `test_ticket_lifecycle` pins
"expire-wins-only-if-processed-first-in-event-order" [pp/core §6] — the
tie-break that decides 429-vs-admit (D6) rests on an order the spec never
defines. One normative sentence fixes this ("timers before fd events" or the
reverse); today it is implementation-defined.

**P9 (medium) — The §5 internal contradiction cluster.** (a) [pp §1] says
`test_router_motivating` "passes unmodified" while [pp/core §1] routes the
same tests through §5 adapters; (b) [pp/core §1]'s unchanged list omits
`test_router_queue`, [pp/core §5] says it "runs unchanged", [pp/core §6]
lists `cancel_hangup` as a delta — three answers to one question in one file;
(c) B2 vs §17 (D2); (d) `abort_all` vs drain (D3). Individually small;
collectively they show the reuse story was written as aspiration, not audited.

**P10 (low–medium) — Two acceptance tests as written are unsatisfiable.**
`test_backpressure_e2e` asserts "no other client's TTFT degrades" while the
slow client still **holds a backend slot/lease** (product design): when that
backend saturates, *every* policy degrades other clients' TTFT — the assertion
needs scoping to a different backend. And "no timer ever fired" in
`test_backpressure` [pp/http §7] is contradicted by the fixed 5 s probe-read
timer and the 1 s tick in the same build [pp/llamacpp §1; pp/http §6].

**P11 (low) — Unbounded/typo'd internals.** "Posted fns run … ≤ `pending()`
per iteration" [pp/http §2.6] is undefined-as-written (all? a constant?);
lazy-canceled timer slots are bounded only by pop pressure (no compaction
rule); resolver queue cap 1024 vs. coalescing bound "max_clients +
3×backends" [pp §11] is fine but stated twice with different rationales.

### 5.2 Spot-check of the THREADED set (audits are not infallible)

**T1 — Health-poller head-of-line stall (real defect, all three passes
missed).** `HealthPoller::tick` runs sequentially on one thread using the
shared blocking `Client` per backend [tp/llamacpp §2]; a wedged-but-listening
backend can hold one probe in `recv` for up to the 600 s non-stream read
timeout [tp §8], starving **every other backend's** probe and model refresh
for that long — the same HOL class the poll spec calls out for itself (B1),
present unlisted in the threaded design. Fix is small (a short dedicated
read-timeout for control probes ≈5 s — ironically what the poll variant
chose). The challenger caught the incumbent a bug.

**T2 — Idle-timeout semantics are stated as a property the threaded code
cannot provide.** [tp §8] promises a per-connection `--client-idle-timeout`,
but the worker's poll timeout only applies *between* requests; a worker
blocked in `acquire()` never idles the conn. The poll variant takes the
sentence literally (D5) — so "pinned identically to the original's effective
behavior" [pp §8] pins it to a behavior the original does not have.

**T3 — `test_router_queue` "QueueTimeout at exact fake time" [tp/core §3] is
not implementable as written**: real `wait_for` slices run on wall clock while
the scoring clock is fake; the test needs either real short timeouts (then
"exact" is false) or a clock-injected wait abstraction (not specified). Poll's
`expire_ticket` makes this class of test cleanly deterministic — an honest
point for the challenger.

**T4 — Minor:** the "probes ≤ 4/s/waiter" cap for the hangup probe appears
only in the C3 matrix row [tp §5.5], never in the §7.2/core §2 behavioral
text an implementer reads; and `getaddrinfo` placement vs. the "L2: no fd
ops under lock" rule is ambiguous (DNS precedes fd creation — safe reading,
but unstated).

Net: the threaded audits genuinely hardened that set (I found no
deadlock/ordering holes and the contract discipline is exemplary), but T1 is a
production-relevant miss — proof that freshness cuts both ways.

---

## 6. Verdict + recommendation matrix

### 6.1 Decision table

| If the project values… | Pick | One-line rationale |
|---|---|---|
| Simplicity of the correctness argument | **Threaded** | Sequential per-request code + pinned lock inventory [tp §4.4] vs. global SM correctness whose normative table is still missing [pp/proxy §3.3] (P1) |
| Single-maintainer hackability / debuggability | **Threaded** | `info threads` = request inventory; one backtrace = one request's truth; poll requires SM-registry archaeology (§4.4) |
| Agent-parallel implementability (blind per-module agents) | **Threaded** | Self-contained specs, blocking stubs, local correctness, TSan catches seams; poll's deltas + live contradictions (D2/D3, P9) are exactly what blind agents mis-resolve (§3.3) |
| Headless testability of core/proxy logic | **Poll** | FakeReactor virtual time + `expire_ticket` beats condvar-vs-fake-clock wall-time tension (T3); best idea in either set [pp/00-infra §3] |
| Spec maturity | **Threaded** | 3 adversarial passes vs 0; poll carries 1 critical + 4 high unresolved issues (§5.1) and threaded 1 real miss (T1) |
| Tail latency at *stated* target scale | **Tie** | Both ≪ inference time; poll wins µs wake paths (B4), loses to B1 HOL stalls on 64 MiB bodies — which are an in-scope v1 input class [tp §8] |
| Memory/conn at target scale | **Tie→Threaded** | Threaded parks slow relays in fixed kernel buffers + a 30–60 KB thread; poll reserves up to 2.2 MiB userspace/conn worst case [pp/http §4] |
| Headroom for 1000s of connections | **Poll** | Real capability (reactor vs. thread-per-conn), though it solves a problem the stated goals exclude |
| Failure isolation / blast radius | **Threaded** | Per-conn try/catch → 500 [tp/http §2]; poll has no exception boundary on the loop and a stuck callback is global (P4, P7) |
| Sanitizer provability ("no leaks/no UB") | **Tie** | ASan/UBSan equal; threaded has more races to find but a plan to find them; poll's dominant risks are logical and sanitizer-invisible (§4.4) |
| Cross-variant code reuse | **Poll (as a plan)** | Pure-layer sharing is real; "tests unchanged" and "one queue implementation" require the core-kernel refactor + spec amendments it never obtained (§2) |
| Fixing a real threaded bug the audits missed | **Poll wins the point** | Async probes cure T1; port that idea to threaded regardless |

### 6.2 Recommendation for THIS project

**Ship threaded v1.** At tens of connections the threaded costs are
unmeasurable (§4.1), its spec is the audited one, and — decisive given the
workflow — it is the variant independent per-module agents can each implement
from one self-contained file with locally verifiable correctness (§3.3). The
poll spec is the best *unaudited* reactor spec I have read; that is not a
qualification to build the product on in the same milestone.

**Keep the poll spec as the sanctioned v2 migration**, and do four cheap things
now so the two tracks converge instead of drifting (§2's shared-seam list):

1. **Extract the pure seam for real:** lift `framing.hpp` (head parser +
   chunked codec) out of threaded http internals, freeze the status event
   schema, and keep `json`/`util` shared — these are true today and cost
   little [pp §17 rows 1, 3, 5].
2. **Make the core admission kernel ticket-first in BOTH variants:**
   implement threaded `Router::acquire` as the `try_acquire` +
   `blocking_acquire` wrapper [pp/core §5], and re-issue threaded core.md §3/§4.4
   against it, so "one queue implementation, one shared test suite (written
   ticket-style)" becomes fact instead of [pp/core §1/§5/§6]'s three-way
   contradiction. This also fixes T3 for threaded.
3. **Restate mockllama and the integration suite as a *behavioral* contract**
   (subprocess CLI + wire assertions, per-variant test-driver shims) rather
   than the false byte-for-byte claim (§2).
4. **Backport the two genuine poll wins into threaded v1:** a short (≈5 s)
   dedicated read timeout for health/models/erase control probes (cures T1),
   and the `loop_stall`-style observability idea expressed as
   `EvAlert{probe_stall}` if it's cheap.

**Before the poll variant may be declared "frozen"** (its own M0 rule) it must:
author the missing transition table (13 states, per-state event legality incl.
no-upstream states, re-admit entry point) and reconcile 13-vs-14 [P1]; pin
cancel/expire-inside-admission-pass semantics [P2]; define hangup_cb-on-own-close
(or ticket ownership by the conn SM) [P3]; add a catch-at-dispatch rule [P4];
order fd-events vs. timers per iteration [P8]; resolve D2/D3 against the shared
goldens; and survive one adversarial pass equivalent to threaded's three.

### 6.3 What would change this recommendation

- **Scale revision:** ≥500–1000 sustained concurrent conns, or many idle
  keep-alive clients (C10K-ish), flips §3/§4 toward poll immediately.
- **Shared-kernel proof:** if step 2 above lands and the same ticket kernel +
  shared suite passes under both the threaded condvar wrapper and FakeReactor,
  poll's remaining risk collapses onto http+proxy alone and the calculus
  rebalances meaningfully — this is the single highest-value de-risking move.
- **Audit parity:** a clean adversarial pass that closes P1–P4 and the D1–D3
  contradictions removes the maturity argument against poll; a *pilot* in
  which one agent implements `test_rsm_transitions` against the fixed table
  without seeing the implementation would be the empirical tiebreaker for the
  agent-workflow question.
- **Workload shift:** if real usage trends to large multimodal bodies (the
  64 MiB default is there because they exist [tp §8]), B1 stops being an edge
  case and threaded's HOL isolation stops being free to give up — that favors
  poll *and* raises the priority of the `Inspecting` off-load hook [pp §18].
- **Evidence from M2:** threaded's http module is its "largest risk" [tp §11];
  if threaded M2 proves flaky in practice while the poll reactor matrix proves
  stable, revisit — but that is a decision for real artifacts, not specs.

---

*Report ends. Both spec sets were treated read-only; this file is the only
artifact created.*

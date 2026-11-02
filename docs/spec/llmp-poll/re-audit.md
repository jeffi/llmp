# llmp / llmp-poll — Fresh-Eyes Re-Audit of the Repair Batch

Reviewer: senior C++ systems architect, fresh eyes, zero prior context.
2026-11-01. Read-only pass over both spec sets in full (16 `.md` files,
~5,970 lines; `.html` artifacts ignored). `comparison.md` read as the
pre-repair baseline; its claims were re-verified against current text, not
trusted. The repair batch's self-reported claims were treated only as targets.

**Citation convention** (as in `comparison.md`): `[tp §n]` = `../llmp/llmp-spec.md`;
`[tp/x §n]` = `../llmp/modules/x.md`; `[pp §n]` = `llmp-poll/llmp-spec.md`;
`[pp/x §n]` = `llmp-poll/modules/x.md`. `[cmp]` = this directory's
`comparison.md`. Findings are numbered **H1–H3 / M1–M8 / L1–L12**.

**Bottom line.** The repair batch is, unusually, mostly real: R1–R10, R12, R13
landed in both sets with matching wording where it matters, the 39-row table
exists and is internally near-consistent, the golden/EvAlert/reuse-claim
reconciliations hold, and the comparison top-5 are each closed by named
artifacts. What remains is one **direct pre-repair contradiction left alive in
the threaded set** (H1), one **outcome-representability hole created by the
new at-enqueue-Reject law** (H2, cross-set), one **poll control-plane API that
cannot express GET** (H3), and a mid-band of shared-seam signature drift and
table/matrix inconsistencies. No criticals.

---

## 1. Ruling-by-ruling verification (targets, not promises)

| R | Claim | Threaded evidence | Poll evidence | Verdict |
|---|---|---|---|---|
| R1 | Scale statement both | [tp §1] “~20 users and up to ~10 backends … low hundreds”; [tp README] l.6–9 | [pp README] “Target scale (normative, matching [tp §1])”, incl. v2-driver framing | **CLOSED** |
| R2 | `--probe-timeout` 5 s whole-transaction, dedicated non-pooled; 600 s = non-stream REQUEST only; threaded `probe()`/`probe_post` | [tp §5.1] `probe_timeout = 5s`; [tp §8] “600 s for non-stream REQUESTS only … probes … dedicated … bounded by `--probe-timeout`”; [tp §9] flag text; [tp/http §2] `probe`/`probe_post` + `Config::probe_timeout`; [tp/http §4] `test_client_probe` (wedged server, pool untouched); [tp/llamacpp §2/§3/§4] serial probes, `EvAlert{probe_iteration_overrun}` once per transition, `test_probe_isolation`; [tp/app §2] mockllama `--fail-hang`; [tp/app §3] `test_wedged_backend` | [pp §1 §8 row], [pp §11 NOTE], [pp/http §5.1 `post_unpooled` + §6 ledger], [pp/llamacpp §1–§4 incl. D1 correction note, `test_probe_timeout_transaction`, `test_probe_iteration_overrun`] | **CLOSED with residue**: [tp/llamacpp §3] final bullet still contradicts the law (**H1**); poll side cannot issue the required GETs (**H3**) |
| R3 | Ticket-first kernel in both; `try_acquire → variant<Lease,TicketId,Reject>`, `cancel_ticket` idempotent first-resolver-wins, threaded-only `acquire()`, AdmitFn exactly-once never-under-L3, QueueTimeout always ticket outcome; shared suite + threaded wrapper suite | [tp §5.2] exact signatures; [tp §4.4] pass/wake protocol; [tp §7.2]; [tp/core §1–§3] incl. `test_ticket_kernel_lifecycle`/`_pass`, threaded-only `test_acquire_wrapper`/`test_threading_smoke`, `router_wait.cpp` | [pp §1 §5.2 row], [pp §5], [pp §7 C3/C4], [pp/core §1–§6] identical signatures, poll-only delivery tests | Signatures **converged** (see §2); BUT the “ONLY NoHealthyBackend/Shutdown at enqueue” pin collides with `--bound-full-policy reject` (**H2**), and the kernel ctor/method surface drifted (**M6**) |
| R4 | Queued-conn client-idle-timeout SUSPENDED both | [tp §7.2] “Queued connections never idle”; [tp §8] suspension sentence; [tp/http §3] “worker parked in acquire() is NOT idle” | [pp §1 §8 row], [pp §4.4-C.3 row], [pp §8], [pp/http §3.2 “a queued conn has no idle timer at all”], [pp/http §6 ledger], `test_server_idle_suspended_queued` | **CLOSED** (cmp D5/T2 resolved) |
| R5 | close ⇒ ticket-cancel before fd close | n/a (threaded wrapper owns ticket) | [pp/proxy §3.5] formal law + mandatory `test_rsm_close_cancels_ticket`; [pp/http §3.1] own-close ⇒ `hangup_cb` once before `close()`; [pp/app §5] `test_queue_inf_client_close_no_leak` | **CLOSED** (cmp P3 resolved) |
| R6 | loop exception boundary + honest wedge caveat | parity anchor [tp/http §2] handler→500 | [pp/http §2.9] catch-at-dispatch → `EvAlert{loop_exception}` → abort one request → loop continues; [pp/proxy §5.1] + “honest caveat” (wedged callback freezes loop; detection post-hoc); [pp/http §2.8] same caveat; `test_loop_exception_boundary`, `test_rsm_loop_exception` | **CLOSED** (cmp P4 resolved) |
| R7 | Normative 39-row table, 13 states, Flushing resolution, per-row tests, M4 gate | n/a | [pp/proxy §3.3] 39 rows; [pp §5] enum 13 + “14 states … is a defect”; [pp/proxy §3.3 (a)(b)(c)] resolutions; [pp §12 M4] table coverage + `test_rsm_illegal_event_rejection` | **CLOSED with defects** — audit in §3: shutdown rows missing (**M7**), abort→Done vs §3.1 convergence law (**M8**) |
| R8 | Admission-pass law both; outcomes collected, fired after pass; poll via `post()`; cancel/expire during pass exactly-once | [tp §4.4] “collect … fire after L3 released”; [tp/core §2] “first resolver … later resolution no-ops … never fires twice”; `test_ticket_kernel_pass` (incl. cancel-racing-pass) | [pp/core §2] lock-free analog + post-delivery + “cancel/expire during pass … exactly once … never re-enter the in-progress pass”; tests `test_admission_pass_post_delivery`, `test_cancel_inside_pass`, `test_worklist_drains_to_fixpoint` | **CLOSED** (cmp P2 fully addressed: re-entrancy (a)–(d) each covered — (d) by “iterates a snapshot list, not the live queue” [pp/core §2]) |
| R9 | /stats golden: +`oldest_lease_age_s`, +`queued_oldest_age_s`; poll `bp_pauses` withdrawn → `EvAlert{bp_stall}` + debug log | [tp §5.3] both fields in pinned list; [tp/status §2] `BackendSnap::oldest_lease_age_s`, `Snapshot::queued_oldest_age_s`; [tp/status §5] `test_render_stats` “SHARED … same golden file in both builds”; [tp/core §1] `BackendStats::oldest_lease_age_s` + `queued_oldest_age()` | [pp §1 §5.3 row] “NO poll-only fields (no `bp_pauses`)”; [pp §13 client-write row], [pp §16-B2]; [pp/http §4] “`bp_pauses` was removed”; [pp/status §3/§5] exact-field golden identical file, `test_bp_stall_alert` asserts `/stats` byte-identical throughout | **CLOSED** — golden field sets match in both directions (§2); gap: after gauge-pull removal the poll console has no fill path for `BackendSnap` (**M5**) |
| R10 | Shutdown drain parity | [tp §9] drain, 503 queued, in-flight ≤ 30 s; [tp §4.4 T2]; [tp/app §3] `test_shutdown` “in-flight stream completes ≤ 30 s grace; queued waiters get 503” | [pp/proxy §2] `abort_all` queued-only, relays drain, force = truncated NOT 503; table rows 33/34; §3.4 drain row; `test_rsm_shutdown_drain_relay`; [pp/app §2] machine ①–⑤ cites shared `test_shutdown` | **CLOSED** (cmp D3 resolved; semantics identical across the three docs) |
| R12 | Shared EvAlert enum; poll-only producers `loop_exception`, `loop_stall`, `bp_stall`; threaded §5.4 lists all three | [tp §5.4] “produces the five codes above; the poll (v2) variant additionally produces `loop_exception`, `loop_stall`, and `bp_stall`” ✔; [tp/status §2] same three in events.hpp comment ✔ | [pp §1 §5.4 row] + [pp §16-B2] ✔; [pp/status §1] shared five + the three ✔ | **CLOSED** — all four places consistent (§2); one stale sub-clause in [pp §16-B2] (**L5**) |
| R13 | Shared-seam manifest (threaded 00-infra §1.1); poll cites, claims framing reuse not parallel impl | [tp/00-infra §1.1]: json / util (superset-only) / status event-schema headers + goldens + pinned /stats list / core kernel minus `router_wait.cpp` / `http/framing.hpp` ✔; [tp/http §2] framing.hpp is exactly that pure file ✔ | [pp/00-infra §0] cites §1.1 authoritatively + “poll SMs drive THIS file, no parallel implementation”; [pp §17] “the byte-shared surface is exactly the shared-seam manifest”; [pp/http §1] same | **CLOSED with residue**: manifest lacks a response status-line parser the poll side needs (**M4**); kernel ctor drift breaks “same files” (**M6**); `test_head_parse` names a threaded test that doesn't exist (**L4**); threaded §1.1 sentence lacks the behavioral-contract clause while [pp/00-infra §0] claims it “verbatim across both sets” (**L3**) |
| (claim) | Mandated shared-suite sentence in both | [tp/00-infra §1.1] clauses 1–2; [tp/core §3] clauses 1–2 + suite “normative for BOTH”; [tp/app §3] “behavioral contract … subprocess CLI + wire assertions” + clauses 1–2 — all three elements present but never as the one sentence | [pp/00-infra §0], [pp §10], [pp/core §1/§5], [pp README dec. 8]: full three-clause sentence, repeatedly | **PARTIAL** (**L3**) — semantic content equal, verbatim parity claimed but not met on the threaded side |

R11 does not exist in the batch list (numbering skips it) — noted for the log,
not a defect of the docs.

---

## 2. Cross-set convergence checks (exact)

**2.1 Ticket-kernel signatures.** `try_acquire(const RouteRequest&,
util::Duration timeout, AdmitFn done) → std::variant<Lease, TicketId, Reject>`,
`cancel_ticket(TicketId, Reject why)`, `expire_ticket(TicketId)`,
`TicketId = uint64_t`, `AdmitFn = std::function<void(std::variant<Lease,Reject>)>`:
identical in [tp §5.2] ≡ [tp/core §1] ≡ [pp §5] ≡ [pp/core §3]. Semantics of
immediate-Reject (NoHealthyBackend/Shutdown only, `done` not called) vs
QueueTimeout-always-ticket-outcome: stated identically in [tp/core §1],
[pp/core §3], [pp §7 C3], [pp/proxy table row 9]. **Converged** — except the
`--bound-full-policy reject` outcome has no representation under that law
(**H2**) and the ctor/shutdown-latch surface drifted (**M6**).

**2.2 /stats golden, both directions.** [tp §5.3] per-backend
`{name,url,slots,active,queued,healthy,warm_holder,last_error,down_since,tps_now,
tok_per_s_ewma,erase_count,oldest_lease_age_s}` + totals `{bindings,queue_depth,
requests_in_flight,clients_active,queued_oldest_age_s}` + `recent` +
`bindings_view`. Poll restates no field of its own ([pp §1 §5.3 row],
[pp/status §3]: “no poll-only fields”), defines only the internal `Gauges` push
struct (not rendered). No `bp_pauses` or any other straggler in any golden
(grep: every `bp_pauses` occurrence in the poll set is a removal notice; zero in
threaded). JSONL: [tp/status §3] stderr identity + additive key sets;
[pp/status §1] unchanged; poll-only codes are additive EvAlert records. **Pass.**
(Consistent nits: `Snapshot` member naming `bindings_total`/`in_flight`/
`last_down_since` vs rendered `bindings`/`requests_in_flight`/`down_since` is
covered by the [tp §5.2] authoritativeness rule — module header names the type,
§5.3 names the JSON. Fine.)

**2.3 EvAlert code lists, four places.** Threaded [tp §5.4] five shared + names
all three poll-only producers ✔; [tp/status §2] events.hpp comment identical
scope ✔; poll [pp §1 §5.4] + [pp/status §1] shared five + producers three ✔.
**Pass.** [pp §16-B2]’s parenthetical (“[orig §5.4] names `loop_exception` +
`bp_stall` … `loop_stall` joins them”) misdescribes current [tp §5.4], which
names all three — stale pre-repair wording (**L5**).

**2.4 Reuse claims vs reality.** Surviving overclaims: none of the old
“entire mockllama / integration sources unmodified” claims remain
([pp §17] behavioral-contract paragraph; [pp/app §5] header “behavioral
contract, not a byte-shared source”; [tp/app §3] same). “Byte-for-byte”
survives only where now true (event structs in `events.hpp`; json; framing),
with the `model.hpp` gauge delta explicitly excluded from the shared list
([pp §17 status row]). The core row’s “every kernel source … same files” is
undercut by **M6** and **M4** but is no longer an overclaim of the old kind.

---

## 3. The 39-row normative table [pp/proxy §3.3]

- **Count:** rows numbered 1–39 ✓; states referenced ⊆ the 13-member `St`
  enum ([pp §5]); “14” appears only as an explicitly-retired defect note
  ([pp §5], [pp/proxy §3.3(a)]) ✓.
- **Flushing:** resolved as final-flush-only in [pp §5], [pp/proxy §3.1],
  §3.3(b), rows 34–37; bp-parking is the `bp_parked` flag of `RelayingBody`
  (rows 29–30, [pp/http §4]) ✓. One stale ledger citation to
  “proxy `Flushing` state” as the water-mark home remains in [pp §13
  client-write row] (**L6**).
- **Test column:** every row names ≥1 test; all names resolve — including
  `test_dns_async` (defined [pp/app §5]) and the kernel-side names
  (`test_router_queue`, `test_ticket_kernel_lifecycle`, `test_lease`, …) which
  exist in [tp/core §3] and are shared per [pp/core §5]. ✓
- **Timers/buffers columns** are consistent with [pp/http §3.2/§6] and the R4
  suspension (rows 7/8 “−I / no I”, row 36 “+I fresh silence window”) ✓.
- **Shutdown rows vs R10:** rows 11/16/20 (503 pre-head), row 33 (drain), row
  34 (force = truncated, never 503, record status 0) match [pp/proxy §2],
  [pp/app §2], and the shared `test_shutdown` [tp/app §3] ✓.
- **Defects:** **M7** (shutdown coverage gap) and **M8** (abort rows vs the
  §3.1 convergence law), detailed in §6.
- [pp/http §3.2]’s server-conn SM legitimately owns its own state names
  (`Dispatched`, `RelayingClient`, `KeepAliveReset`, `Closed`) — separate
  machine, pinned by the §3.1 “owned by http Server SM” note; not a 13-vs-N
  violation, though the name overlap invites confusion the docs don’t flag.

---

## 4. Concurrency re-derivation (threaded)

- **AdmitFn-after-pass:** kernel never blocks [tp §4.4]; the only waits are
  wrapper `wait_for` slices on L8, which atomically releases L8; L3 is never
  held across a wait, a callback, or I/O; legal nesting is exactly
  L3→{L4,L6}, L6→L4 [tp §4.4 lock table]. A callback re-entering Router after
  the pass takes L3 fresh — no holder-on-wait edge exists anywhere, so the
  lock graph stays acyclic. **No deadlock route found.**
- **L8 law vs “leaves never held while acquiring anything else”:** L8 is held
  only by (i) the wrapper’s wait loop (released during `wait_for`; CancelFn
  and `cancel_ticket`/`expire_ticket` are invoked outside the hold — pinned by
  “never held across any Router/http/logging call” [tp §4.4 L8 row]) and (ii)
  a resolver firing after L3 release. Kernel never holds L3+L8 simultaneously
  (“releases L3 *first*, then takes L8”). Wrapper-then-cancel ordering: racing
  `cancel_ticket` against an already-stored outcome is a first-resolver no-op;
  TicketWait is caller-created/caller-destroyed and resolvers never touch it
  after `notify_one`. **Consistent as written.** (The L8 mechanism is new
  enough that an implementer note on “release L8 before evaluating CancelFn”
  would help; the rule is derivable from the L8 row, so not a finding.)
- **Stale inventory reference:** the atomics-hygiene bullet still says shared
  state goes “behind **L1–L5**” [tp §4.4, Atomics section l.222] — pre-L6/L7/L8
  text (**L1**).

---

## 5. comparison.md — top-5 and D-list closure

| Item | Verdict today | Where |
|---|---|---|
| P1 (critical: table missing, 13-vs-14, Flushing, re-admit entry) | **CLOSED** | [pp/proxy §3.3] table; [pp §5]; §3.3a entry pin; [pp/proxy §3.2] “no upstream before `DnsResolving`” |
| P2 (high: AdmitFn re-entrancy half-specified) | **CLOSED** | [pp/core §2] (a)–(d) + §3 pass algorithm + delivery tests |
| P3 (high: Queued ticket dangles on llmp-initiated close) | **CLOSED** | [pp/proxy §3.5] + [pp/http §3.1] own-close⇒hangup_cb + mandatory test + e2e mirror |
| P4 (high: no exception boundary) | **CLOSED** | [pp/http §2.9], [pp/proxy §5.1], tests |
| P5 (medium: fd budget / EMFILE) | **CLOSED** (minor typo, **L9**) | [pp/app §4] enumerated +8; [pp/http §3.2] accept-error rule (50 ms retry, no spin); `test_accept_flood` |
| D1 probe timing delta | **CLOSED** (both sides now share `--probe-timeout`; [pp/llamacpp §1] correction note) — threaded residue **H1** | |
| D2 `bp_pauses` vs golden | **CLOSED** | §2.2 above |
| D3 `abort_all` vs drain | **CLOSED** | §1 R10 row |
| D4 negative DNS cache | **CLOSED as declared** — [pp §16-B9], [pp/http §5.6] | |
| D5 idle-vs-queued | **CLOSED** | §1 R4 row |
| D6/P8 in-iteration ordering | **CLOSED** — [pp/http §2.6] “timers → fd events → posts”, pinned on real backends + FakeReactor [pp/00-infra §3], `test_ticket_deadline_order`, `test_reactor_core`; threaded side honestly OS-decided [pp §16-B4] | |
| P6 /stats location MVC amendment | **CLOSED as declared** — [pp §16-B10], [pp/status §3] | (but see **M5** for the unfilled console half) |
| P7 stall blind spot | **CLOSED as honestly scoped** — [pp/http §2.8] “stated, not papered over” | |
| P9 contradiction cluster | **CLOSED** — [pp/core §5] “no adapter, no translation”, three-way list replaced by one shared-suite statement | |
| P10 unsatisfiable tests | **CLOSED** — [pp/app §5] `test_backpressure_e2e` scoped to a different backend; [pp/http §7] `test_backpressure` excludes tick/probe timers explicitly | |
| P11 unbounded internals | **CLOSED** — [pp/http §2.5] compaction bound ≤ 2× live; [pp/http §2.6] “drain exactly the posts enqueued at phase entry” | |
| T1 threaded HOL | **CLOSED** — `--probe-timeout` + `test_probe_isolation` (H1 is the leftover sentence) | |
| T2 idle semantics | **CLOSED** (R4) | |
| T3 fake-clock untestability | **CLOSED** — [tp/core §3] “QueueTimeout at exact fake time via `expire_ticket`” now literally implementable; wrapper-suite note bans exact-time assertions on wall clock | |
| T4 hangup-probe cap only in C3 | **NOT CLOSED** (minor; unchanged) — **L2** | |

No comparison issue survives unaddressed except T4 (low) and the residues
filed below.

---

## 6. Open findings, ranked

### HIGH

- **H1 (threaded, contradiction — pre-repair text left alive).**
  [tp/llamacpp §3] final bullet: “All requests carry `Connection: keep-alive`;
  nothing here bypasses the pool” directly contradicts [tp/llamacpp §2]
  (“They NEVER ride the keep-alive pool”), [tp §8], and [tp/http §2 `probe()`].
  An adapter implementer who follows §3 re-introduces exactly the T1 poller
  head-of-line stall the batch was created to fix.
  *Fix: delete the bullet / replace with “control-plane traffic uses dedicated
  non-pooled `probe`/`probe_post` conns (§2); only request-path relay uses the
  pool.”*
- **H2 (both sets, outcome-representability gap created by the R3 pin).**
  [tp §7.2]: bound-full policy `Reject` → “429 immediately (an at-enqueue
  `Reject`, not a ticket outcome)”; but [tp §5.2], [tp/core §1] and
  [pp/core §3], [pp/proxy row 9] pin immediate Reject to **ONLY**
  `NoHealthyBackend`/`Shutdown`, `QueueTimeout` is never at-enqueue, and the
  `Reject` enum {QueueTimeout, NoHealthyBackend, Shutdown} has no
  policy-reject value. `--bound-full-policy reject` is unimplementable without
  breaking one of the two pinned laws (and `translate_reject`’s 429 mapping
  [tp/proxy §2] implies a value nobody defined).
  *Fix: add `Reject::BoundFull` (or explicitly reuse `QueueTimeout` at-enqueue
  with the §7.2 sentence rewritten) in both sets + a `test_ticket_kernel_*`
  row for the policy-reject outcome.*
- **H3 (poll, frozen API cannot express GET).**
  [pp/http §5.1] `Client` offers only `post_stream` / `post` /
  `post_unpooled(path, headers, body, txn_timeout, cb)` — no method parameter,
  no GET — yet [pp/llamacpp §1] declares `probe_health_async` = “GET /health
  via post_unpooled op” (and `refresh_models_async` = GET /v1/models,
  `get_slots_async` = GET /slots, all control-plane GETs per [tp/llamacpp §1]).
  POSTing `/health` fails on real llama.cpp; the “frozen sketch” forces the
  implementer to invent surface during M4.
  *Fix: add `OpId get_unpooled(path, headers, txn_timeout, cb)` (or a `Method`
  parameter on `post_unpooled`) in [pp/http §5.1] and align [pp/llamacpp §1].*

### MEDIUM

- **M4 (cross-set, shared-seam signature gap).** [pp/http §1] describes the
  manifest entry as “request/response head parser” and §5.4 parses the response
  status line “(shared framing code, §1)”, but [tp/http §2 framing.hpp] exposes
  no status-line *parser* (only `serialize_status_line`). Either add
  `parse_status_line` to the manifest file or poll ships a parallel parser —
  which [pp/http §1] explicitly forbids.
- **M5 (poll, status data-flow hole after R9/push).** Gauge pulls were removed
  ([pp/status §3]) and `snapshot()` “touches nothing but L4”, but `Gauges`
  ([pp §5]) carries only four global counters + erase counts. The shared
  `BackendSnap`/console golden (§3 per-backend `●active/slots … DOWN 2m11s`)
  has no specified fill path — per-backend `slots`/`url`/`active`/`queued`/
  `down_since` never reach the model, and /stats (loop-filled) vs console
  (event-derived) become two divergent Snapshot-fill paths. *Fix: extend
  `Gauges` with a startup backend-static table + per-backend counters, or pin
  event-derived derivation rules in [pp/status §3].*
- **M6 (cross-set, kernel ctor/method drift).** [pp/core §2] gives the shared
  Router an injected `ResolutionSink*` “additive defaulted ctor param”, and
  §4 + [pp/app §2 ②] use `router.begin_shutdown()`; [tp/core §1]’s frozen
  Router (the *same file* per the manifest) declares neither. One shared source
  cannot have two public surfaces. *Fix: amend [tp/core §1] ctor + add
  `void begin_shutdown()` (threaded: latches at-enqueue `Reject::Shutdown`),
  noting the wrapper never calls it differently.*
- **M7 (poll, table coverage gap).** [pp/proxy §3.3] says “no transition exists
  outside it — unlisted pairs take the violation path (LOG_ERROR + R5-close +
  debug abort)”, yet `ev_shutdown` has no row for `HeadReading`/`BodyReading`
  (the §3.4 matrix first row *does* define shutdown there: finish-or-close,
  force at grace) and no row 33-style drain entry for `Flushing` (matrix row
  covers “RelayingBody / Flushing”). A literal implementer aborts on shutdown
  mid-head. *Fix: add rows (HeadReading/BodyReading + ev_shutdown → finish-or-
  close/Done) and (Flushing + ev_shutdown → same state, drain).*
- **M8 (poll, abort rows contradict §3.1).** [pp/proxy §3.1]: aborts “converge
  on `Completing`/`Flushing`, so the completion bookkeeping exists exactly
  once”. Table rows 4/10/15/19/27/37 jump straight to `Done`; row 27 even says
  “Done … lease → normal Completing bookkeeping” in one cell. Whether
  `EvRequestDone`/record assembly runs for post-`EvRequestStart` aborts
  (rows 19/27) is unspecified — exactly the flag/status history the threaded
  side records ([tp/proxy §2] step 9). *Fix: route rows 19/27 through
  `Completing` (or state that abort-to-Done runs Completing actions inline
  without sink writes) and reconcile §3.1.*
- **M9 (both sets, dependency-graph inconsistency).** [tp §10] row `core` =
  “util, json, status”, and Router/AffinityIndex take `status::StatusSink*`
  ([tp/core §1]); but [tp/core §3 header line] and [pp/core §3 header line]
  both say “Depends on: `util`, `json`”, while [tp/00-infra §2] pins
  `target_link_libraries` “exactly per the dependency graph in llmp-spec §10 —
  violations fail review”. *Fix: one-word edit in both core.md headers (+
  status).*
- **M10 (threaded, retry-set drift).** [tp §7.3] puts
  `RecvTimeout`/`RecvEof`-before-head in the retry set; [tp/proxy §2]
  (“Retry (§7.3)”) lists only {ConnectRefused, ConnectTimeout, SendFailed,
  BadResponse}; [pp/proxy §4] correctly includes “`RecvEof/RecvTimeout` before
  head”. As written, threaded proxy would truncate-500 where core law says
  retry — a behavioral delta between the variants. *Fix: add the two errors to
  the [tp/proxy §2] set.*
- **M11 (threaded, frozen-header declaration gap).** `CancelFn` is used in
  [tp/core §1]’s frozen `acquire(...)` signature but never declared in
  core.md; it exists only in the [tp §5.2] sketch — and the authoritativeness
  rule ([tp §5.2]) makes module headers the contract. *Fix: add
  `using CancelFn = std::function<bool()>;` to the core.md router (or
  router_wait) header block, marked threaded-build-only.*

### LOW

- **L1** [tp §4.4, Atomics bullet 3]: “anything else shared goes behind
  **L1–L5**” — stale inventory (L6/L7/L8 exist). *Fix: L1–L8.*
- **L2** [tp §5.5 C3]: hangup-probe rate cap “≤ 4/s/waiter” still appears only
  in the matrix row, never in [tp §7.2]/[tp/core] behavior text (comparison
  T4, still open). *Fix: mirror the cap into §7.2.*
- **L3** Shared-suite sentence parity: [tp/00-infra §1.1] ends at
  “threaded-only.”; [pp/00-infra §0] claims the three-clause sentence is
  “verbatim across both sets” (third clause only in [tp/app §3]). *Fix: append
  the behavioral-contract clause to the threaded §1.1 sentence.*
- **L4** [pp §17 http row] / [pp/http §7]: shared pure test `test_head_parse`
  — the threaded set’s framing test is named `test_framing` [tp/http §4]; the
  shared-name doesn’t resolve there. *Fix: rename one side (`shared-sync`
  would catch it only for sources, not CTest names).*
- **L5** [pp §16-B2] parenthetical: “[orig §5.4] names `loop_exception` +
  `bp_stall` … `loop_stall` joins them” — current [tp §5.4] names all three.
  *Fix: “names all three as poll-only producers”.*
- **L6** [pp §13, client-write row] still locates water-mark complexity in
  “proxy `Flushing` state (proxy.md §3.3)” — contradicts the R7 resolution
  (bp parking = `bp_parked` flag of `RelayingBody`; Flushing = final flush).
  *Fix: cite `RelayingBody[bp_parked]`.*
- **L7** [pp §4.4-C.1]: “`--shutdown` window unchanged” names a flag that
  exists in no CLI surface ([tp §9], [pp §11]); the 30 s grace is fixed.
  *Fix: “the fixed 30 s grace, unchanged”.*
- **L8** [pp README dec. 15] and [pp/00-infra §3] still call the threaded
  wrapper `blocking_acquire()` — the canonical name is `acquire()`
  (`router_wait.cpp`) in both core specs. *Fix: rename references.*
- **L9** [pp/app §5 `test_accept_flood`]: “tolerates `EMFILE/ENOBUFS/EMFILE`”
  — duplicate; [pp/http §3.2] enumerates `EMFILE/ENOBUFS/ECONNABORTED`.
  *Fix: correct the list.*
- **L10** [pp README “Decision Log … extends the original log #1–16”] — the
  original log now runs to #17 (the repair batch itself). *Fix: #1–17.*
- **L11** Relative-link depth: [pp/http] (5 occurrences incl. its own header
  link), [pp/llamacpp] (6), [pp/proxy] (4), [pp/status] (3) cite
  `../llmp/...`, which from `modules/` does not resolve; the set’s own
  convention ([pp README l.46–48]) is `../../llmp/...` (correctly used in
  00-infra/app-integration/core). *Fix: batch replace in those four files.*
- **L12** [tp/core §2] health-events bullet: “`EvAlert{all_backends_recovered}`-
  style clearing is implicit via `EvBackendState`” — quotes a code name that is
  deliberately not in the shared enum; risks an implementer emitting an
  undeclared code. *Fix: “no recovery alert; clearing is implicit via
  `EvBackendState`.”*

### Checked and clean (non-findings worth pinning)

Ticket signatures, Reject semantics, AdmitFn exactly-once/never-under-L3,
pass law, /stats golden both directions, EvAlert four-place list, R10
three-way parity, R4/R5/R6/R8 mechanics, iteration-order pin (D6/P8),
fd-budget arithmetic, Options↔CLI 1:1 in both sets (all §9 flags, all §5
poll flags), every table Test-column name resolving, every poll-added test
file listed in [pp/00-infra §1] matching core/http/proxy/app §test-lists,
mockllama `--fail-hang` present for both isolation tests, threaded deadlock
re-derivation (§4 above), L8/cancel_ticket ordering.

---

## 7. Verdicts

**(a) llmp-poll as a buildable-v2 spec — PASS-WITH-FIXES.**
The batch converted comparison.md’s “not frozen” set into one whose normative
artifacts (table, pass law, exception boundary, close-invariant, drain
machine, iteration order, golden discipline) now exist and interlock. It is
not yet hand-to-an-agent clean: H3, M4, M5, M7, M8 must land first — H3 and
M4 block `http`/`llamacpp`, M5 blocks `status`, M7/M8 block `proxy` M4-gate
honesty. None is architectural.

**(b) llmp as the imminent-build v1 spec — PASS-WITH-FIXES.**
The ticket re-architecture is coherent, deadlock-free by construction, and
test-backed; the wrapper/L8 law is sound. Build-blocking only in the sense of
ambiguity: H1 (one contradictory sentence in the module an implementer owns —
fix before dispatching the llamacpp agent), H2 (policy `reject`), M10, M11,
M9. The lows are hygiene.

**(c) Cross-variant convergence claims — PASS-WITH-FIXES.**
The mandated sentence, the shared-seam manifest, the shared golden, the
EvAlert list, and the kernel call surface genuinely match today — a real
recovery from comparison §2’s “false as stated”. Remaining convergence work:
H2 (shared law gap), M6 (kernel ctor/shutdown surface), M4 (manifest
completeness), L3/L4/L5/L8 (wording/name stragglers). The honest restatement
of mockllama + integration as behavioral contracts holds in both directions.

**Finding counts:** critical 0 · high 3 (H1–H3) · medium 8 (M4–M11) ·
low 12 (L1–L12).

*Report ends. This file is the only artifact created; both spec sets and
`comparison.md` were treated read-only.*

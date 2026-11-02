# Module — core (poll variant) — DELTA SPEC (complete as a delta)

Depends on: `util`, `json`, `status` (emitter interface only). This file **amends**
[../../llmp/modules/core.md](../../llmp/modules/core.md) (`[oc §n]` = a
section of that spec); everything not amended here applies verbatim.

## 1. What does NOT change (normative, and test-enforced)

`Backend`, `BackendRegistry`, `PromptDigest`/`make_digest`/
`session_id_for_digest`, `SessionKey`, `Binding`, `AffinityIndex` (resolve /
index / touch / refs / sweep / evict_backend, deepest-hit + ambiguity rules,
shorter-digest replacement), `SelectionPolicy`/`StaticWeightPolicy` (§7.1
formula incl. warm penalty, `cache_reserve == 0`, tie-break chain), the
health state machine (§7.4: Unknown-not-a-candidate, immediate-Unhealthy,
offline cadence input, binding eviction + warm clear on down, all-down grace
from `last_ok`), `Reject`, `Lease` move semantics + exactly-once release +
warm refresh on release, the **single ticket sequence**, **bound waiters own
their backend's releases**, head-of-queue no-barging, `Spill` fallback into
the global FIFO, exclude-as-never-candidate (decision time **and every
queue wake**), determinism rules, and every `EvQueue`/`EvQueueTimeout`/
`EvBackendState`/`EvSessionBound`/`EvSessionEvicted` emission point
(§5.5 C9). Test reuse is the SHARED-SUITE statement and nothing stronger:
**the shared ticket-kernel suite runs unchanged in both variants (fake
clock); blocking-wrapper and transport tests are threaded-only; scenario/
integration suite is a BEHAVIORAL contract run against either binary**
([../../llmp/modules/00-infra.md §1.1],
[../../llmp/modules/core.md §3]). The kernel sources are the same files;
the shared suite is the same files (`test_ticket_kernel_lifecycle`,
`test_ticket_kernel_pass`, `test_router_queue`, `test_router_motivating`,
`test_router_motivating_cancel_hangup`, `test_router_failover`,
`test_health_states`, `test_lease`, `test_digest`, `test_affinity`,
`test_policy`); the threaded-only suite (`test_acquire_wrapper`,
`test_threading_smoke`) is not compiled in this build.

Removed from THIS build's surface: the blocking `acquire()` wrapper and
`CancelFn` live in `router_wait.cpp` [../../llmp/modules/core.md §1], which
the poll build never compiles — cancellation arrives from events:
`Router::cancel_ticket(id, why)` fired by the proxy's `Queued` state on any
client-Conn close or shutdown (proxy.md §3.5); core remains I/O-free and
never probes anything. The ≤250 ms wait-slice predicate loop is gone:
admission is re-evaluated at *events* (release / health change / ticket
ops), which is exactly what the slices were approximating.

## 2. Locking + the SHARED ADMISSION-PASS LAW (replaces [oc §2] first bullet)

`Router`/`AffinityIndex` are **loop-owned**: no mutex in release builds.
Debug builds replace the lock with `LLMP_ON_LOOP(reactor)` affinity asserts
at every public entry point (`try_acquire`, `release`, `on_health`,
`cancel_ticket`, `expire_ticket`, index ops, `sweep`, `snapshot`) and at
`Lease` destruction.

**Admission-pass re-entrancy law (SHARED kernel law — this is [../../llmp/
llmp-spec.md §4.4] "AdmitFn never runs under L3", restated for the lock-free
poll build where the loop itself is the constraint):**

- During an admission pass (lease release / health change / timer expiry /
  `expire_ticket` / `cancel_ticket` / ticket join-leave), the kernel mutates
  its queues and **collects outcomes into a local list**; `AdmitFn` callbacks
  fire **after the pass completes and the kernel is no longer mid-operation**.
  Queue containers are fully consistent by then — callbacks never observe or
  mutate a half-applied pass (this also closes the classic
  mutate-while-iterating trap: the pass iterates a snapshot list, not the
  live queue).
- **In poll, firings are delivered via `Reactor::post()`** — the kernel never
  re-enters the caller, and an `AdmitFn` therefore never runs on top of
  `release()`/`on_health()`/`expire_ticket()` on the C++ stack. A pass's
  posts drain in the same iteration (http.md §2.6 order), before the next
  timer/fd batch. Wiring (keeps core `Reactor`-free, §7): the kernel takes
  an injected `ResolutionSink*` (additive defaulted ctor param — `nullptr`
  ⇒ fire inline at pass end on the causing thread, which is exactly the
  threaded build's law [../../llmp/llmp-spec.md §4.4], so the shared kernel
  source stays one file for both); the poll app injects a two-line shim
  whose `submit(fn)` is `reactor.post(fn)` (app-integration §1).
- `cancel_ticket` / `expire_ticket` occurring **during** a pass (e.g. from an
  earlier callback of the same pass, or from a `Queued`-state hangup fired by
  a post) resolve **exactly once** — first resolver wins, later resolution is
  a no-op — and never re-enter the in-progress pass; they re-run admission
  only after it (or find the ticket already resolved).
- A callback may call `try_acquire` (proxy retry re-entry): it gets a fresh,
  **higher** ticket number — fairness preserved, no recursion, no barging.

Everything else in [oc §2] — the acquire algorithm, bullet-for-bullet — is
normative text unchanged, now executed by the admission pass in §3. Event
emission to `StatusSink` and the `EvictSink` call stay synchronous *inside*
the pass (loop→L4 + loop→loop, same points as the original); only `AdmitFn`
deferment is the pass-completion rule.

## 3. Non-blocking acquisition API (frozen signature; replaces `acquire`)

```cpp
namespace llmp::core {
using TicketId = uint64_t;          // == the §7.2 ticket number (shared alias,
                                    // [../../llmp/modules/core.md §1])
using AdmitFn = std::function<void (std::variant<Lease, Reject>)>;
//   EXACTLY-ONCE contract (shared law, §2): fires on the loop thread via
//   post() AFTER the admission pass that resolved it completes. For a queued
//   ticket, `done` is the ONLY outcome channel: Lease on admission,
//   Reject::QueueTimeout via expire_ticket, Reject via cancel_ticket.
//   First resolver wins; later resolution is a no-op.

class Router {
 public:
  // Same construction as [oc §1]. SHARED signature — identical argument
  // order/names/semantics to [../../llmp/modules/core.md §1]: `timeout` is
  // RECORDED ON THE TICKET (nothing fires it by itself); in this variant the
  // Queued state arms one loop timer per ticket that calls
  // expire_ticket(id) at deadline (`inf` → no timer).
  // Returns: Lease (admitted now) | TicketId (queued; `done` will fire) |
  //          Reject (NoHealthyBackend / Shutdown / BoundFull ONLY —
  //          BoundFull = policy `reject` at-enqueue (§7.2) → 429; `done` not
  //          called; QueueTimeout is ALWAYS a ticket outcome, never
  //          returned here).
  std::variant<Lease, TicketId, Reject>
  try_acquire(const RouteRequest&, util::Duration timeout, AdmitFn done);

  void cancel_ticket(TicketId, Reject why);  // client hangup / shutdown /
                                    // retry abandon: idempotent, FIRST
                                    // RESOLVER WINS; resolves done(why) once
                                    // + EvQueue(depth-1) leave.
  void expire_ticket(TicketId);    // queue timeout seam: resolves
                                    // done(Reject::QueueTimeout) +
                                    // EvQueueTimeout (emitted before the
                                    // AdmitFn fires), then leave (EvQueue);
                                    // no-op if already resolved.
  void release(BackendId, util::TimePoint now);      // [oc §1] unchanged
  void on_health(BackendId, bool ok, std::string err, util::TimePoint);
  int queued_total() const;  int queued_for(BackendId) const;
  std::vector<BackendStats> snapshot(util::TimePoint) const;  // lock-free read
};

// THREADED-BUILD-ONLY convenience — DOCUMENTED HERE FOR COMPLETENESS, NOT
// COMPILED IN THIS BUILD (it lives in `router_wait.cpp`,
// [../../llmp/modules/core.md §1]; the poll build links the kernel without
// it). try_acquire + ticket-local condvar wait in ≤ 250 ms slices evaluating
// CancelFn; poll callers NEVER call it — the request SM owns the TicketId
// and cancels on any abort (proxy.md §3.5):
//   std::variant<Lease, Reject> acquire(const RouteRequest&,
//                                       util::Duration timeout,
//                                       const CancelFn& cancel);
}
```

**Admission pass** (the algorithm formerly interleaved with the condvar
wait; pure, synchronous, runs on the loop):

1. On any wake source — `release(X)`, `on_health` transition, ticket
   join/leave — run `admit_round()`: for X (if wake is release or its
   backend's health changed) re-run the bound-FIFO head-of-queue admission
   predicate first (**bound owns X's releases**, unchanged), then the global
   FIFO head-of-queue unbound waiters re-run §7.1 scoring with their stored
   `exclude` lists. All-down grace (§7.4) is evaluated in the same pass and
   rejects waiters via their `AdmitFn`.
2. Admitted waiters get `AdmitFn(Lease{...})` **in ticket order — collected
   into the pass's outcome list and posted via `Reactor::post()` after the
   pass completes** (§2 law; the continuation — proxy SM step — runs off the
   kernel's stack, in the same iteration's post drain). A continuation that
   queues a new ticket (retry re-entry) gets a *fresh, higher* ticket number,
   and if that enqueue triggers further admission it runs as its own pass
   after the current one — the worklist of passes drains to a fixpoint,
   ticket-order preserved, never recursive, never reordering past lower
   tickets.
3. The predicate checks are the original ones verbatim (admissible ∨
   reject-condition), minus `stop` (shutdown = proxy cancels all tickets —
   see §4).

## 4. Shutdown

No `Reject::Shutdown` from inside core waits anymore (there are no waits).
The app shutdown machine (app-integration §2) cancels every outstanding
ticket via `cancel_ticket(id, Reject::Shutdown)` — the observable outcome
(503 for **QUEUED** clients only) is unchanged [orig §9, shared
`test_shutdown` [../../llmp/modules/app-integration.md §3]]. **IN-FLIGHT
relays are not core's or `abort_all`'s business: they DRAIN** up to the 30 s
grace; only grace expiry force-aborts them (truncated stream, NOT 503 —
head already sent; proxy.md §2/§3.3 row 34, R10). The enum value stays;
core returns it directly only for `try_acquire` called while
`router.begin_shutdown()` (tiny method: refuses new tickets) is latched.

## 5. Running the SAME core tests in both worlds (exact wording, both sides)

**The shared ticket-kernel suite runs unchanged in both variants (fake
clock); blocking-wrapper and transport tests are threaded-only; scenario/
integration suite is a BEHAVIORAL contract run against either binary.**
([../../llmp/modules/00-infra.md §1.1], [../../llmp/modules/core.md §3].)
Concretely, for this build:

- The shared suite *is* ticket-native on both sides — the same sources
  (`test_ticket_kernel_lifecycle`, `test_ticket_kernel_pass`,
  `test_router_queue`, `test_router_motivating`,
  `test_router_motivating_cancel_hangup`, `test_router_failover`,
  `test_health_states`, `test_lease`, `test_digest`, `test_affinity`,
  `test_policy`) compile into both builds against the same kernel; there is
  no "adapter" and no translation — the old blocked-call-style test bodies
  were reissued ticket-first in the threaded set ([../../llmp/modules/core.md
  §3]) and this build consumes them verbatim. `test_router_motivating`
  never queues (every `try_acquire` returns an immediate `Lease`).
- `test_acquire_wrapper` + `test_threading_smoke` (8 real threads) and the
  http transport suites are **threaded-only — not compiled here**. There is
  no shared `test_blocking_adapter.cpp` in this build: the threaded blocking
  surface is `router_wait.cpp` + its own wrapper suite (above), and the
  poll side proves the same kernel behavior with FakeReactor wiring
  (§6 additions).
- Poll-only analog of `test_threading_smoke`: `test_router_reactor_smoke`
  (label `slow`) — FakeReactor-driven 50 concurrent virtual requests × 200
  acquire/release transitions against 2 backends, asserting active ≤ slots,
  FIFO/bound fairness at every release, all continuations exactly-once,
  final state clean; plus the real-loop variant runs under the integration
  concurrency sweep (app-integration §5).

## 6. Acceptance-test deltas

Inherited **unchanged**: the entire shared ticket-kernel suite of §5 (fake
clock). Not compiled here: the threaded-only wrapper suite
(`test_acquire_wrapper`, `test_threading_smoke`) — blocking-wrapper and
transport tests are threaded-only (§5). The shared `test_ticket_kernel_pass`
already pins (a) pass-collected firing — callbacks see fully-applied post-
pass state — and (b) cancel-inside-a-pass resolving exactly once
([../../llmp/modules/core.md §3]); this build asserts the same through the
FakeReactor. Added (poll-specific delivery law of §2):

- `test_admission_pass_post_delivery`: no `AdmitFn` ever runs on the kernel's
  C++ stack (asserted by a stack-depth/`in_pass` tripwire in the test
  double); every firing is a `post()` (FakeReactor `post_count` increments);
  all firings of one pass land after the pass, in ticket order.
- `test_cancel_inside_pass`: `cancel_ticket` invoked from an earlier
  callback of a pass racing a later ticket's admission → first resolver
  wins, later resolution a no-op, `AdmitFn` once per ticket; a
  Lease-already-collected ticket whose continuation path cancels a sibling
  resolves both sides exactly once (no lost Lease, no double fire).
- `test_admitfn_try_acquire_no_recursion`: an `AdmitFn` that calls
  `try_acquire` (retry re-entry) re-enters Router only through a fresh post
  drain — no recursion; new ticket gets a strictly higher number; fairness
  preserved against a waiting lower ticket.
- `test_worklist_drains_to_fixpoint`: cascading release → admit → cancel →
  admit chains reach a stable state with zero pending posts and every
  callback fired once, order pinned: pass, posts drain, next due events.
- `test_ticket_deadline_order`: `expire_ticket` racing a release at the SAME
  fake instant resolves by the loop's iteration order (timers before fd
  events — http.md §2.6): expire-wins-only-if-processed-first, and the
  tie-break rule itself is now spec-defined, not implementation-defined
  (closes audit D6/P8; threaded side leaves it OS-decided, §16-B4).
- `test_router_reactor_smoke` (§5).

## 7. Agent Brief

You own `src/core/` and `tests/core/` (shared with the threaded variant's
owner — the queue internals are the shared crown jewel; a change here is
reviewed against BOTH spec sets). Keep core free of `Reactor` includes: the
affinity/queue code knows only `util::TimePoint` and an injected
`LLMP_ON_LOOP` hook macro, so it also compiles into the threaded build.

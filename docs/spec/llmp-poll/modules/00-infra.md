# Module 00 — Shared Infrastructure (poll variant) — DELTA SPEC

This file **amends**
[../../llmp/modules/00-infra.md](../../llmp/modules/00-infra.md)
(`[oi §n]` = a section of that spec). Repo layout, CMake rules, warnings
baseline, testkit core macros, timing-slack `test::latency()` /
`LLMP_TEST_SLACK`, header-purity CI check, namespaces, error style, and the
M0 "all headers frozen as stubs" rule are unchanged except as below.

## 0. Shared-seam manifest (authoritative cross-variant citation)

The byte-shared file list is the **shared-seam manifest** of
[../../llmp/modules/00-infra.md §1.1]: all of `json`; all of `util`
(superset — additions only, incl. poll-consumed `loop_assert.hpp`); the
`status` **event-schema headers** + console/JSONL goldens + the pinned
`/stats` field list; the `core` **ticket-first kernel** (the blocking
`acquire()` wrapper is isolated in `router_wait.cpp`, compiled by the
threaded build only); and `src/http/include/llmp/http/framing.hpp` (pure
head-parse + chunked codec — the poll SMs drive THIS file, no parallel
implementation, http.md §1). Everything under `src/http` beyond that header
(`reactor*.cpp`, `connbuf.hpp`, server/client SMs, `resolver.*`) and
`src/proxy/request_sm.*` is this variant's **divergence surface**. Test
rule, verbatim across both sets: **the shared ticket-kernel suite runs
unchanged in both variants (fake clock); blocking-wrapper and transport
tests are threaded-only; scenario/integration suite is a BEHAVIORAL
contract run against either binary.** Component shape rules (continuation-first
kernels, injected clock/delivery, callback-never-under-lock, pinned-list
contracts, reuse-tier honesty) are codified in
[../../llmp/component-doctrine.md] — inherited by every module agent;
violations fail review.

## 1. Layout deltas

```
src/http/  + include/llmp/http/reactor.hpp     # Reactor interface, EventHandle,
                                               # TimerHandle, Io/Ev flags
           + include/llmp/http/framing.hpp     # head parser + chunked codec,
                                               # PURE — extracted shared file
                                               # (also consumed by threaded variant)
           + include/llmp/http/resolver.hpp
           + reactor.cpp        # facade: create(), heap, post queue (R1), stall
           + reactor_epoll.cpp  # Linux ET          │ the only platform-ifdef
           + reactor_kqueue.cpp # macOS/BSD         │ files in the whole repo
           + reactor_poll.cpp   # portable fallback │ (extends [oi]'s one-cpp rule)
           + connbuf.hpp        # bounded buffer + water marks (header-only)
           + resolver.cpp       # resolver thread + loop-owned cache
src/proxy/ + include/llmp/proxy/request_sm.hpp
           + request_sm.cpp     # the RSM (proxy.md §3)
tests/http/ + test_reactor_core.cpp test_timer_heap.cpp test_fd_reuse_stale_event.cpp
              test_post_from_thread.cpp test_backpressure.cpp test_connect_matrix.cpp
              test_resolver.cpp       # + renamed/kept originals (http.md §7)
              test_loop_exception_boundary.cpp test_server_idle_suspended_queued.cpp
tests/proxy/ + test_rsm_transitions.cpp test_rsm_cancel_matrix.cpp
               test_rsm_retry_reentry.cpp test_rsm_backpressure_relay.cpp
               test_rsm_shutdown_states.cpp test_rsm_queued_hangup_fastpath.cpp
               test_rsm_illegal_event_rejection.cpp test_rsm_close_cancels_ticket.cpp
               test_rsm_shutdown_drain_relay.cpp test_rsm_loop_exception.cpp
tests/core/   + test_admission_pass_post_delivery.cpp test_cancel_inside_pass.cpp
               test_admitfn_try_acquire_no_recursion.cpp
               test_worklist_drains_to_fixpoint.cpp test_ticket_deadline_order.cpp
               test_router_reactor_smoke.cpp  # shared ticket-kernel suite files
               # compile UNCHANGED here (core.md §5); the threaded-only wrapper
               # suite (test_acquire_wrapper, test_threading_smoke) is NOT
               # compiled in this build
```

`llmp_http` links nothing extra (no -lpthread beyond what `util` already
needs for the resolver thread + L5). The `LLMP_ON_LOOP` macro lives in
`<llmp/util/loop_assert.hpp>` (util delta: header-only, compiled out under
`NDEBUG`).

## 2. Conventions deltas

- Lock inventory for `DEBUG_LOCK_ORDER` reduces to **L4, L5, R1** (all
  leaves); `LLMP_ON_LOOP` covers what L3/L6/L7 asserts used to catch
  (llmp-spec §4.4-C.6). New locks still require amending llmp-spec §4.4-C.2
  first (same review gate as [oi §4]).
- **No-block rule** added to the review checklist exactly where [oi §4]
  lists threads/locks rules: any callback registered with the Reactor must
  return without blocking syscalls (llmp-spec §3.1); CI's debug runs carry
  the 5 s callback watchdog so violations surface as test failures, not
  heisenbugs.
- Shared-file discipline: files in the **shared-seam manifest** (§0 above =
  [../../llmp/modules/00-infra.md §1.1], as cited by llmp-spec §17) carry a
  first-line comment `// SHARED(llmp,llmp-poll): identical bytes; amend
  orig spec + both test sets together` — a CI script (`scripts/shared-sync.sh
  --check`) diffs the two checkouts' shared lists and fails on drift.

## 3. testkit additions — FakeReactor (the poll variant's TDD keystone)

`testkit/llmp/test/fake_reactor.hpp` (header-only, implements `Reactor`):

```cpp
class FakeReactor final : public http::Reactor {
 public:
  // virtual clock: no real sleeps; now() advances only via advance()
  void advance(util::Duration);              // fires due timers in order,
                                             // single now-snapshot semantics
  // event injection against handles returned by add():
  void inject(EventHandle, unsigned ev);     // queued; run() drains once
  void auto_close_check();                   // asserts every add() had a
                                             // drop() before fd close
  // deterministic stale-event stress:
  void force_reuse_slot(EventHandle);        // next add() reuses the slot
                                             // (generation bumped)
  size_t post_count() const;  void drain_posts();   // resolver stub results
  void set_callback_budget(util::Duration);  // >budget → stall-alert probe
  struct IterStat { size_t iters; util::Duration max_cb; unsigned stale_dropped; };
  IterStat stats() const;
  // run() executes queued injections + due timers ONCE (loop-once semantics);
  // run_until(pred, max_iters) helper; nothing here touches real fds except
  // tests that pair it with real sockets through an optional bridge mode.
};
```

Also new: `test::SlowResolverHook` (drives app-integration §5 DNS test),
`test::PipePair` scripted peer (slow-read/write schedules for
`test_backpressure`), and a `FakeReactor` **iteration-order pin** matching
http.md §2.6 exactly (due timers in deadline/FIFO order → injected fd
events → entry-snapshot batch of posts) so core's deadline tie-break test
(core.md §6 `test_ticket_deadline_order`) is deterministic against the fake
and the real backends alike. The threaded `acquire()`-wrapper harness
adapter is **threaded-only** (it belongs to `router_wait.cpp`'s wrapper
suite, [../../llmp/modules/core.md §1/§3]) and is NOT built or referenced
from poll tests (core.md §5). Determinism rule: any FakeReactor test must
pass 1000 consecutive runs bit-identical (CI `-R rerun-failed ×10` smoke).

## 4. Build presets

[oi §2] presets unchanged (`mac-release`, `mac-debug-asan`,
`ubuntu-gcc-release`, `ubuntu-gcc-debug-asan`, `tsan`). No new **build**
switches for io backends — `--io-model` is runtime (matches [oi §2]'s
"runtime behavior is CLI-only"); the loop-assert mode rides the existing
Debug presets (`LLMP_ON_LOOP` active iff `!NDEBUG`). `tsan` preset scope
per app-integration §6.

## 5. CI script deltas

`scripts/ci.sh` (same interface): after the default run, executes
`IO_MATRIX="--io-model poll"` re-run of the reactor/proxy/integration suites
(ubuntu additionally runs the native leg twice: `epoll` explicit + `poll`;
mac: `kqueue` explicit + `poll`); `--tsan` runs the narrowed list
(app-integration §6); `shared-sync.sh --check` gates llmp-spec §17 file
identity; `-Werror` policy unchanged.

## 6. Definition of Done (M0 gate delta)

[oi §6] plus: `reactor.hpp`, `framing.hpp`, `resolver.hpp`,
`request_sm.hpp` frozen as compiling stubs; `FakeReactor` stub compiles and
one demo test (`test_reactor_core` skeleton) registered; shared-sync check
wired into `ci.sh`.

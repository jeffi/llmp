# Module — status (poll variant) — DELTA SPEC

Depends on: `util`, `json`. This file **amends**
[../../llmp/modules/status.md](../../llmp/modules/status.md) (`[os §n]` =
a section of that spec). Everything not amended applies verbatim:
event structs, `StatusSink`, `StatusModel` state application, console format
§3 (goldens shared), JSONL stream identity = **stderr** (unchanged),
`render_stats` field list, t/s estimators, allocation bounds, MVC role
split.

## 1. Emission topology

Single emitter class: **the loop**. `emit()` is now called only from the
loop thread (core admission, proxy RSM, llamacpp async-probe callbacks,
timers) — the interface stays virtual (shared code paths) but the
thread-safety burden shrinks to "loop writes, view reads". `emit()` remains
non-blocking (short L4 hold, copy-in). **No new event STRUCTS in v1**; the
`EvAlert` code list is the **shared enum** of
[../../llmp/modules/status.md §2]/[../../llmp/llmp-spec.md §5.4]
(`all_backends_down`, `erase_failed`, `slots_unsupported`,
`evict_queue_overflow`, `probe_iteration_overrun`), and this variant adds
poll-only code STRINGS on the shared enum's producer side: `loop_stall`
(stall detector, §5/§16-B2), `loop_exception` (dispatch boundary, http.md
§2.9), `bp_stall` (sustained water-mark parking, http.md §4 / proxy.md §3.3
row 29 — replaces the withdrawn `bp_pauses` stats field). Schema stays
additive by design ([os §3]).

## 2. The view thread — decision: **kept** (README dec. 14)

Console/JSONL rendering stays on `ViewThread` (T3) with its own condvar
timed tick. Justification: `write()` to stderr can block indefinitely
(flow-controlled terminal, dead pipe, full disk with `--log-file`); on the
loop that would stall **every** connection — precisely the hazard [os §1]
T5 exists for. The blocking-write argument from the original applies
unchanged and there is no async-stderr story worth inventing. `ViewThread`
API unchanged; its join is **last** in shutdown (llmp-spec §4.4-C.1) so it
logs its own retirement.

## 3. Gauge pull → push (replaces [os §4] snapshot protocol; C18 delta)

Pull-gauge callbacks are **removed**: they existed to fetch loop-owned
counters from the view thread under lock-order discipline. In this variant
the view thread must not call into loop-owned code at all. Instead:

```cpp
// <llmp/status/model.hpp> addition
void StatusModel::update_gauges(Gauges);   // loop thread only; short L4 hold
Gauges StatusModel::gauges() const;        // merged by snapshot() under L4
```

The loop calls `update_gauges` on every state-changing transition (accept,
admit, release, ticket join/leave, health change, erase) and on every
`--tick-interval` fire; staleness is therefore ≤ one loop iteration
(behavioral delta §16-B6: none observable at the 10 s render cadence).
`snapshot()` now touches **nothing but L4** — the "pull gauges before
acquiring L4" protocol [os §4] becomes structurally unnecessary. The
`test_snapshot_vs_emit_deadlock` regression [os §5] is **retained** (two
threads hammering emit+snapshot; the gauge-provider leg is replaced by a
push-during-snapshot interleaving) because L4 is still the one shared lock.

**`/stats` — SHARED exact-field golden (R9).** `/stats` is served on the
loop and fills the SAME `Snapshot` shape from fresh loop-owned sources, then
`render_stats` emits the pinned field list of
[../../llmp/llmp-spec.md §5.3] — **no poll-only fields; `bp_pauses` and any
per-live-request additions are removed** (the threaded golden has no
per-live-request entries; live t/s surfaces only as per-backend `tps_now`).

**Single fill path (console + stats share one `Snapshot`):** the app pushes
the backend **static table** (`{name, url, slots}`, from validated config)
once at startup via `StatusModel::init_backends(...)` (short L4 hold, before
the loop starts); per-backend dynamic numbers (`active`, `queued`,
`down_since`, `oldest_lease_age_s`) arrive on every `update_gauges` push
(llmp-spec §5, `Gauges.live`) and erase counts via `erase_counts`.
`snapshot()` merges static + live + event state under L4 into ONE `Snapshot`
that serves the console golden, JSONL, and — per the B10 amendment — feeds
the loop-served `/stats` render identically. No divergent fill paths.
This build supplies the two shared stall gauges as follows:
`oldest_lease_age_s` per backend = age of the oldest held lease (the
request in `RelayingHead`/`RelayingBody` on that backend with the earliest
acquire; 0 when `active == 0`); totals `queued_oldest_age_s` = age of the
global FIFO head ticket (0 when `queue_depth == 0`). `test_render_stats`
is the **exact-field golden shared byte-identically across variants**
([../../llmp/modules/status.md §5]). Water-mark telemetry lives in
`EvAlert{bp_stall}` + a debug log counter only (§1, http.md §4).
**Declared MVC amendment (P6):** `/stats` rendering moves from the view
thread's `StatsView` to the loop, so "snapshot() is the only read path"
([os §4]) is amended for `/stats` only — console + JSONL still render via
`snapshot()` on T3; no new cross-thread request path exists (the loop
answers its own HTTP request with loop-owned data; the view thread never
renders stats here). Declared as behavioral delta §16-B10.

## 4. Locks

L4 survives (leaf): loop `emit`/`update_gauges` vs view `snapshot`/render.
L5 (logger) survives. No other status locks. The original L3→L4 nesting
notes become vacuous (no L3); R1 (reactor) never nests with L4.

## 5. Acceptance-test deltas

Shared unchanged (exact-field goldens are cross-variant, §3):
`test_model_apply`, `test_tps_estimator`, `test_console_golden`,
`test_jsonl_schema`, `test_render_stats` (asserts EXACTLY the shared §5.3
field list incl. `oldest_lease_age_s` + `queued_oldest_age_s`, NO per-live-
request entries, NO `bp_pauses` — identical golden file in both builds),
`test_view_thread` (real thread — view thread is real in both variants),
`test_snapshot_vs_emit_deadlock` (per §3, no gauge callback). Added:
`test_gauge_push` (push visibility ≤ 1 fake iteration; snapshot never calls
foreign code — asserted by a tripwire gauge setter that aborts if invoked;
storm of 100k pushes + concurrent snapshots bounded memory, ASan+TSan);
`test_loop_stall_alert` (FakeReactor + slow callback double → exactly one
`EvAlert{loop_stall}` per `--status-interval`, JSONL key golden — and its
documented blind spot: a *blocking* double is reported only after it
returns, http.md §2.8); `test_bp_stall_alert` (sustained water-mark parking
→ rate-limited `EvAlert{bp_stall}`, JSONL key golden; `/stats` output
byte-identical to the shared golden throughout — the R9 guard).

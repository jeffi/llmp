# Module — llamacpp (poll variant) — DELTA SPEC

Depends on: `util`, `http`, `core`, `status`. This file **amends**
[../../llmp/modules/llamacpp.md](../../llmp/modules/llamacpp.md)
(`[ol §n]` = a section of that spec). Everything not amended applies
verbatim: the verified llama.cpp facts (§1), probe/erase **decision**
rules, dual cadence values, `--erase-on-evict` semantics incl.
processing/paused never erased and schema-drift tolerance, 501 →
`EvAlert{slots_unsupported}` once-per-backend + stop, debounce rule,
`EvAlert{erase_failed}`, `BackendDown` notice skipping, ModelRegistry union
rules and document shape.

## 1. Adapters become async, loop-resident

No blocking `http::Client` calls exist (http.md §5), so:

```cpp
class Adapter {                      // replaces blocking members of [ol §2]
 public:
  using BoolCb  = std::function<void (bool ok, std::string err)>;
  using ModelsCb= std::function<void (std::optional<std::vector<std::string>>)>;
  void probe_health_async(BoolCb);          // GET /health via get_unpooled
  void refresh_models_async(ModelsCb);      // GET /v1/models
  void get_slots_async(std::function<void(std::optional<std::vector<SlotInfo>>)>);
  void erase_idle_slots_async(std::function<void(int n, std::string err)>,
                              util::TimePoint now);   // injected-clock debounce
  // ALL four control-plane ops run on DEDICATED NON-POOLED connections
  // (http.md §5.1 get/post_unpooled) with the ENTIRE transaction (connect +
  // head + body) bounded by opts.probe_timeout (← the SHARED --probe-timeout
  // flag, default 5 s) — mirroring the threaded Adapter::probe/probe_post
  // ([../../llmp/modules/llamacpp.md §2], [../../llmp/llmp-spec.md §8]). They
  // never ride the keep-alive pool and NEVER inherit the 600 s non-stream
  // REQUEST read timeout (that budget belongs to the proxy request path
  // only). A probe timeout is a probe FAILURE (health probe → on_health
  // (false)), not a transport bug — same rule as threaded [ol §3].
  // erase_idle_slots decision logic (which slots, schema drift) is the
  // SAME pure function as the threaded variant, extracted to
  // `select_erase_targets(json::Value&)` — shared, table-tested unchanged.
  uint64_t erase_count() const;      // loop-pure gauge reads (push, C18)
  util::TimePoint last_erase() const;
};
```

> **Correction of a prior misstatement (audit D1):** this set previously
> described the 5 s read bound as "the same as the threaded probe's implicit
> blocking-read bound". That was WRONG: the threaded probe rode the shared
> `http::Client` and the **600 s** value is the non-stream *REQUEST* read
> timeout, not any probe budget ([../../llmp/llmp-spec.md §8]). The convergence
> batch gave BOTH variants the same *explicit* `--probe-timeout` (default 5
> s, whole transaction, dedicated connection); the threaded HealthPoller's
> head-of-line stall (one wedged-listening backend starving every other
> backend's probes) was fixed there by exactly that flag
> ([../../llmp/README.md] #17b, `test_probe_isolation`
> [../../llmp/modules/llamacpp.md §4]). Poll probes are async and isolated by
> construction; the *budget* is now the shared flag on both sides — no
> delta (llmp-spec §16 "closed as NON-deltas").

```cpp
class HealthPoller {                 // no thread, no blocking — same tick
 public:
  void tick(util::TimePoint now);    // loop timer (--tick-interval); due-set
                                     // per cadence; fires *_async probes;
                                     // feeds Router::on_health + ModelRegistry
                                     // from the completion callbacks (C14/C15)
  // Scheduling-overrun observability (SHARED code, both variants produce
  // it — ../../llmp/modules/llamacpp.md §2): if probe SCHEDULING slips — i.e.
  // due backends are still waiting when --health-interval has fully elapsed
  // since the round began (loop busy, backlog of in-flight probes) — emit
  // EvAlert{probe_iteration_overrun} ONCE per down→overrun transition,
  // cleared when a round fits; no per-tick spam.
};
```

**One-in-flight guard per backend per probe kind**: `tick` skips a due
backend whose previous probe op hasn't completed — that op is itself
bounded end-to-end by `--probe-timeout` (default 5 s, ENTIRE transaction
connect+head+body, dedicated non-pooled conn; §1) — so no probe storms and
no unbounded backlog; `test_health_poller`/`test_dual_cadence` assertions
carry over unchanged (driven by FakeReactor virtual time instead of a
fake-thread tick).

## 2. Timers and the EvictSink queue (L6 removal)

Health cadence, model refresh (`health_interval×4`), erase debounce
("at most once per `tick_interval`", injected clock) — all loop timers or
timestamp compares (http.md §6 ledger). The app-owned `EvictNotice` queue
(C10) becomes a **loop-owned deque** — cap 256, drop-oldest +
`EvAlert{evict_queue_overflow}` behavior **identical**, just lock-free;
drained by the tick timer into `erase_idle_slots_async`, `BackendDown`
notices skipped (unchanged).

## 3. ModelRegistry (L7 removal)

Written only from probe completion callbacks and read by the `/v1/models`
handler — both loop callbacks → no mutex; debug `LLMP_ON_LOOP` assert
instead. `oai_models_document()` may return a cached rendered document
regenerated on `update` (same output contract).

## 4. Acceptance-test deltas

Shared **behavioral contract** (same wire assertions against mockllama —
per-variant build, app-integration §5): `test_health`,
`test_models`, `test_slots_parse`, `test_erase` (incl. fake-clock debounce
via the injected `now`), poller cadence tests below under FakeReactor:
`test_health_poller`, `test_dual_cadence` — same schedules asserted, now
with async completions injected at scripted virtual times, including
**probe straddling a tick** (in-flight guard) and probe completion landing
after a health flip (`on_health` idempotence per [ol §3]). Added:
`test_async_probe_no_block` (FakeReactor iteration-time bound while probes
are outstanding — proves no wait state), `test_evict_deque_overflow`
(lock-free deque keeps cap/alert semantics),
`test_probe_timeout_transaction` (FakeReactor wedged-backend double:
accepts, never responds → the probe op resolves as a FAILURE at exactly
`--probe-timeout` on the fake clock — connect+head+body as ONE budget, not
per-leg; a fresh dedicated conn per probe asserted via post/conn counters;
no pool checkout occurred; other backends' probes unaffected — poll analog
of the threaded `test_probe_isolation` [../../llmp/modules/llamacpp.md §4]),
`test_probe_iteration_overrun` (script a due backlog spanning >
`--health-interval` → `EvAlert{probe_iteration_overrun}` fires exactly ONCE
per down→overrun transition, none while rounds fit, a new one only after
recovery-then-re-overrun — same recording-sink assertions as threaded).

# Module — app, mockllama & Integration Testing

Depends on: all modules. `app` is the final wiring; `mockllama` is the test double
that makes hermetic integration possible; integration tests are the acceptance gate
for the whole product.

## 1. `src/app/main.cpp`

Responsibilities (no logic, only assembly):

1. `util::parse_args` → `Options` → `util::validate` (exit 2 on error, 3 on listen
   failure); `log_init`.
2. Build `core::BackendRegistry`, `core::AffinityIndex` (injected with the app's
   **`EvictSink`**: a bounded notice queue, cap 256, drop-oldest with
   `EvAlert{evict_queue_overflow}` — llmp-spec §5.5 C10),
   `core::StaticWeightPolicy`, `core::Router`; `status::StatusModel` (+
   `status::ViewThread` running `ConsoleStatusView`, and `JsonlEventView` when
   `--log-json`); one `http::Client` per backend (`max_conns = slots + 2`);
   `llamacpp::Adapter` per backend; `llamacpp::ModelRegistry`;
   `llamacpp::HealthPoller` (adapters + router + registry); `proxy::Pipeline`.
   Gauge providers (C18) wire `Server::active_conns()`, `AffinityIndex::size()`,
   `Router::snapshot()` (incl. per-backend `oldest_lease_age_s`),
   `Router::queued_oldest_age(now)`, and `Adapter::erase_count()/last_erase()`
   into snapshots. The pull closure is registered BEFORE the server exists and
   the poller may run at any moment after, so the server reaches it through an
   `std::atomic<const http::Server*>` set once the object is constructed and
   cleared the instant the accept loop is gone (T4/T5 are still joined after
   that, and a late pull must not read a dying object). Null ⇒ "nothing is
   listening yet", which is the honest value for `clients_active`.
2a. **KV panel cache (v0.3, `--ui-slots`)**: one `llamacpp::SlotsCache` declared
   beside the gauge pull (it is read there) and handed to
   `HealthPoller::set_slots_cache()` where the poller is built — BEFORE the
   health-poller thread starts, so no tick can run without somewhere to put what
   it reads. The pull copies entries out per backend into
   `BackendSnap::slots_state/slots_age_s/slots_note/slots_detail`, translating
   the cache's enum to the §5.3 string vocabulary in `main.cpp` (status must not
   learn llamacpp's types to carry a panel) and computing the age against the
   pull's own `now`. With `--no-ui-slots` the fields keep their `off`/`-1`
   defaults, which is the honest answer rather than a lookup. The cache's mutex
   is a leaf held only for a copy, so this stays inside the C18 contract: a
   wedged backend can make the panel stale, never make a reader wait.
2a′. **Identity cache (v0.4, unconditional)**: one `llamacpp::PropsCache`
   declared beside the gauge pull and handed to
   `HealthPoller::set_props_cache()` where the poller is built, same
   before-the-thread-starts rule. The pull copies entries out per backend into
   `BackendSnap::props_state/props_age_s/props_note/props`, translating the
   cache's enum to the §5.3 string vocabulary via `status_props_state()` and
   dating the age only for reads that produced (or carried) facts. Unconditional
   by decision — one ~600 B fetch per backend per healthy epoch is cheaper than
   the flag, the flag's help text, and the panel state explaining the flag —
   so there is no "off" default to keep: an unseen backend renders `pending`,
   the honest "not yet".
2a″. **Scoreboard cache (v0.4, `--ui-backend-metrics` DEFAULT OFF)**: one
   `llamacpp::MetricsCache` declared beside the gauge pull and handed to
   `HealthPoller::set_metrics_cache()` where the poller is built — handed out
   UNCONDITIONALLY, like the KV cache, because the gate lives in the poller
   (`metrics_polling()` = cache AND flag) and a default build pays nothing for a
   pointer it never writes. The pull, however, checks the flag itself before
   consulting the cache: with `--no-ui-backend-metrics` every row keeps its
   `off`/`-1` defaults, which is the answer rather than a lookup. With the flag
   on, entries are copied out per backend into
   `BackendSnap::metrics_state/metrics_age_s/metrics_note/metrics` via
   `status_metrics_state()`, dating the age only for reads that produced (or
   carried) facts — the age of a `404` would read like a live panel gone quiet.
   `StatsMeta` carries both the flag and its cadence
   (`ui_backend_metrics`/`ui_backend_metrics_interval_s`) so the page can say the
   scoreboard line was never asked for, and age a stale scoreboard against
   its own interval instead of a guess.
2b. **Dashboard read credential (v0.3)**: mint `opts.ui_token =
   util::random_hex(16)` ONLY when `opts.ui && ui_token.empty() &&
   !api_keys.empty()`, and log it once at Info (`dashboard token (read-only:
   /stats, /stats/stream) <hex>`) BEFORE the socket starts accepting — it is the
   only place the value exists. No key configured means no token: the read lane
   is already open and printing a secret nobody needs is its own exposure. Then
   fill `Pipeline::Deps::meta` (version, build, the address ACTUALLY bound after
   `listen()`, tune, start instant, ui/ui_slots/ui_interval), which is why the
   Pipeline is constructed AFTER the bind: the envelope must never need a
   mutable value a handler could read mid-update.
3. `util::signal` install; threads: accept loop (main), health-poller ticker,
   maintenance ticker (sweep + reap_idle + drain the EvictSink queue →
   `Adapter::erase_idle_slots`, skipping `BackendDown` notices, debounced).
4. `http::Server` with limits from Options; handler = `Pipeline::handle`.
4b. **Nothing is installed alongside the binary (v0.3).** The dashboard's three
   assets (`src/ui/dashboard.html`, `app.css`, `app.js`) are turned into C++
   literals by `cmake/embed_assets.cmake`, run from an `add_custom_command` that
   depends on them — so editing `app.js` rebuilds, where a
   `configure_file`/configure-time embed would silently serve the copy that
   existed when CMake last configured. There is deliberately no static directory:
   no path resolution means no traversal surface, and `llmp` on a remote host
   still serves its own page over the ssh tunnel that reaches it.
5. Startup banner (log Info): listen addr, backend table (name, url, slots,
   speed), queue/session policy summary, **effective fd limit vs need (§8)**,
   JSONL mode indicator — this is the operator's ground truth.
6. Graceful shutdown per llmp-spec §9, joining threads in the §4.4 order
   (accept loop → workers → ticker → poller → view thread last); a
   `Shutdown` log line is emitted by the view thread just before join so the
   console records its own retirement.

## 2. `tools/mockllama/` — Mock llama.cpp Server

A real HTTP server built on `llmp_http` (dogfooding) exposing just the surface in
llamacpp spec §1, with test-controllable behavior via CLI:

```
mockllama --port P [--slots N] [--model NAME[,NAME2]]
          [--speed TOKS] [--first-token-delay MS] [--tokens N]
          [--hold]                 # never complete (capacity saturation tests)
          [--control-port P]       # GET /control/release?n=N → complete the
                                   # next/oldest N held requests;
                                   # GET /control/state → live JSON (same
                                   # fields as --state-file)
          [--fail-connect] [--fail-health] [--no-slots-endpoint]
          [--fail-hang]            # accept the TCP conn, then NEVER respond
                                   # (wedged-backend simulation: probe
                                   # isolation, llamacpp §4)
          [--fail-after N]         # drop connection mid-stream after N events
          [--echo-session]         # include received X-LLMP-Session in response
          [--speed-after N=VAL]    # generations N+1.. report VAL in timings
                                   # (pacing unchanged) — M6c drift witness
          [--load-curve flat|reciprocal]
                                   # REPORTED per-stream tps = speed/k at k
                                   # concurrent streams (reciprocal, M6d
                                   # curve tests); flat = speed always
          [--prefill-floor MS]     # ADD MS to the REPORTED prompt_ms on turns
                                   # with prompt_n > 0 — the per-turn floor a
                                   # real box spends inside its own prompt_ms
                                   # (cache lookup + batch admission + first
                                   # token; decision #41). A turn that reused
                                   # its whole prompt still reports
                                   # prompt_n = prompt_ms = 0. TIMINGS
                                   # REPORTING ONLY, like --speed-after:
                                   # stream pacing, wall-clock behavior and
                                   # prompt_n/cache_n stay exactly what --speed
                                   # and the slot LCP produced. Default 0 =
                                   # the exact pre-#41 uncached·1000/speed.
                                   # A DIFFERENT thing from --prefill-ms,
                                   # which is slot-shape simulation (synthetic
                                   # busy-slot OCCUPANCY for --slots-shape
                                   # strata) and says nothing about any
                                   # reported timing
          [--prefill-floor-after N=MS]
                                   # generations 1..N report --prefill-floor,
                                   # N+1.. report MS (the --speed-after
                                   # precedent on the floor axis; its OWN
                                   # generation counter, so a box may drift in
                                   # rate and in floor at once without the two
                                   # witnesses consuming each other's
                                   # generations; MS may be 0)
          [--state-file PATH]      # dump JSON state on exit (conns seen, max
                                   # concurrent requests, per-slot prompt hashes,
                                   # health_probe_count, erase_count)
```

Behavior model:
- Enforces `--slots` concurrency internally (excess → queue forever, like llama.cpp;
  tests should rarely exceed it).
- Tracks per-"slot" last prompt: computes LCP of incoming prompt vs slot contents
  (chars, coarse) to emulate cache-hit reporting: `timing_ms` field in response
  includes `prompt_eval_ms = f(uncached_chars / speed)` — plus `--prefill-floor`
  MS on turns with `prompt_n > 0` (decision #41: the mock learned the per-turn
  floor real boxes report inside `prompt_ms`, which is what makes the floor's
  arithmetic provable instead of argued from a live log). `test_prefill_floor_flag`
  pins the flag as reporting-not-behavior — one flag apart, two otherwise
  identical boxes differ by EXACTLY the floor in reported `prompt_ms` (both key
  names), while `prompt_n`, `cache_n`, `predicted_ms` and `predicted_per_second`
  are identical; a full hit reports `prompt_n = 0` / `prompt_ms = 0` with the
  floor armed; `--prefill-floor-after` is pinned as each generation's OWN delta;
  and an llmp leg pins the `done` JSONL carries the inflated `prompt_ms` verbatim
  (the record the offline fit reads). **Integration tests can
  assert cache affinity via reported timings**, not just headers. The same
  object is ALSO emitted under the real llama.cpp key `timings`, carrying the
  production key names additively (`prompt_n`, `prompt_ms`, `cache_n`,
  `predicted_n`, `predicted_per_second` = `--speed`; decision #33) so the
  proxy's C7b/C7c extraction exercises production key paths.
- Streams SSE at `--speed` tok/s with `: ping` keepalives every 30 s (mockable
  interval); non-stream returns a full OpenAI chat object (usage counts derived
  from `--tokens`).
- `/slots` reflects its internal model; `action=erase` clears slot state and
  increments an `erase_count` visible in `--state-file`.
- Deterministic content: completion text = `"tok0 tok1 ..."` so body-preserved
  relay tests (§8 invariant) can assert byte equality.

## 3. `tests/integration/` — Scenario Suite

Full pipeline (llmp binary as a subprocess, config via CLI only — exactly how users
run it; also validates CLI end-to-end). The scenario suite is a **behavioral
contract** (subprocess CLI + wire assertions) across llmp variants: the shared
ticket-kernel suite (core §3) runs unchanged in both variants (fake clock);
blocking-wrapper and transport tests are threaded-only.

- `test_motivating_example`: 3 mockllama (jaguar slots=2 speed=2, taddy-1/2
  slots=1 speed=1 — speeds modeled by `--speed` timing), scripted agents A–E
  following the llmp-spec §7.1 trace, asserting placement via `X-LLMP-Backend`
  + mockllama state files + `/stats` warm holders. **Pinned choreography**
  (accelerated config `--session-ttl 30 --cache-reserve 30
  --queue-timeout 5`): requests are held open via mockllama `--hold` / released
  via a control endpoint, so in-flight vs finished states are explicit — B
  stays in flight through step 8; E's decision asserts taddy-2 (fewer-active
  tie-break); a second variant releases D first and asserts E → jaguar (the
  §7.1 mechanism note). This is THE acceptance test for the product thesis.
- `test_concurrency_sweep`: 12 clients × growing conversations vs jaguar-only
  (slots=2): assert never >2 concurrent at backend (state file max_concurrent),
  queue drains FIFO, no 5xx other than configured timeouts.
- `test_failure_topology`: kill mockllama mid-stream (SIGKILL) → client sees
  truncated stream, other conversations unaffected, `/stats` shows unhealthy +
  last_error; restart mockllama → rejoined, traffic resumes. **Kill during
  queue wait:** kill the backend a bound waiter is queued on → waiter receives
  429 after its (short, configured) timeout, NOT a silent re-admission
  (policy=wait semantics).
- `test_shutdown`: SIGTERM with in-flight stream completes ≤ 30 s grace; queued
  waiters get 503; process exits 0; ASan clean.
- `test_smoke_bench` (M5, informational, non-gating): loopback llmp-vs-direct
  overhead (p50/p99 per request) and SSE passthrough throughput, logged for v2
  headroom tracking; asserts only a gross bound (p99 added overhead
  < 5 ms via `test::latency` slack) to stay CI-quiet.
- `test_console_output`: llmp subprocess stderr captured with
  `--status-interval 0.2 --log-level debug`: status line appears with expected
  backend summary while traffic flows (active/slots; t/s within ±20% of
  mockllama's configured speed after the estimator's 2 s warm window),
  dirty-only suppression when idle, `done` lines per request, `bind` reason
  lines; `--no-request-log` variant; `--log-json` stderr lines parse as JSONL
  with golden key sets and **replace** human lines (§9).
- `test_backend_offline_cycle`: kill mockllama #2 (SIGKILL) mid-life → console
  DOWN line ≤ 1 s (failure-driven via in-flight request), traffic avoids it,
  its bindings vanish (`/stats` bind count drops, no warm penalty for it),
  health probe count flat at the (accelerated `--offline-probe-interval 1`)
  cadence; restart mockllama → UP line ≤ 2 s, rejoins candidates as cold, new
  traffic rebinds; meanwhile conversations on other backends unaffected.
- `test_wedged_backend` (probe-isolation, end-to-end): mockllama #2 `--fail-hang` (accepts
  the TCP conn, never responds — probes neither refuse nor answer) with
  accelerated `--probe-timeout 0.3 --health-interval 1`: #2 goes DOWN via
  probe timeout; mockllama #1/#3 keep their probe cadence **within
  tolerance** (`test::latency` slack on probe-count gaps from
  `/control/state`); one `probe_iteration_overrun` WARN (not per-tick spam);
  requests keep flowing to healthy backends; `/stats`
  `oldest_lease_age_s`/`queued_oldest_age_s` move with held/queued load and
  return to 0 when idle (§5.3).
- `test_opencode_shape`: replay recorded OpenCode-style request bodies
  (checked-in anonymized fixtures: multi-part content, tools arrays, assistant
  prefill, tool_call turns, reasoning params) through llmp→mockllama —
  parseable, digest-stable (same fixture twice → same binding), body preserved
  per §8 invariant. (**Fixture capture starts day one** — anonymized real
  OpenCode traffic feeds the `canonical_prompt` goldens during M1; M5 replays
  the full corpus end-to-end.)

## 4. Real-hardware Test Scripts (M5)

`scripts/topology-llama.sh` — starts 3 local llama-server processes on this Mac
(64 GB, Metal):

```
llama-server -m <Qwen3-4B.gguf> --port 18001 -np 2 -c 8192 --slots --metrics   # "jaguar"
llama-server -m <same> --port 18002 -np 1 -c 4096 --slots                      # "taddy-1"
llama-server -m <same> --port 18003 -np 1 -c 4096 --slots                      # "taddy-2"
llmp --backend jaguar=http://127.0.0.1:18001,slots=2,speed=2.0 \
     --backend taddy-1=http://127.0.0.1:18002 --backend taddy-2=http://127.0.0.1:18003
```

- RAM budget: 3 × ~3 GB model + KV ≈ 12–15 GB — safe. Small model choice:
  Qwen3-4B Q4_K_M or llama3.2-3B (fast Metal prefill for cache experiments).
- `scripts/load-gen.py`: simulated multi-user traffic against a LIVE proxy, for the
  audits no unit mock can produce — several concurrencies lived at once, output
  lengths across a range, and prefix reuse (a growing conversation resolves to the
  SAME digest-derived session, §6.4, so `bind reason=prefix` and `cache_n` appear).
  Four archetypes (chatter / poller / rag / oneshot), each because an audit table
  needs its shape; a PHASE PLAN walks in-flight count over `--duration` (default
  30m) because a flat load leaves r(k) unmeasured and the fitted curve stays the
  formula's guess; content is written by the fleet itself, then asked about. It
  pairs with `scripts/tune-check.py`, and its `--manifest` is the join to the JSONL
  audit. That join needs two things the client is normally given neither of: the
  audit's `session` is digest-derived (§6.4, no request header carries it), so the
  key is `req_bytes` — and the proxy's `X-LLMP-Backend` RESPONSE header supplies the
  placement, which turns `(bytes, maybe)` into `(bytes, backend)`. The manifest also
  records the client-side `usage` (`prompt_tokens_details.cached_tokens`) and the
  box's own `timings`: the independent witness the tier's byte-based estimates have
  none. Both load-shaping controls fail silently rather than loudly, which is why
  they are stated as invariants: the phase plan is enforced (a worker naps when the
  target is already in flight) and `--users` bounds SIMULTANEOUS users (a retired
  session frees its slot), or a long run quietly drifts to no load at all and the
  audit reads as a box the tuner failed to learn from.
- `scripts/smoke-opencode.sh`: configures a `~/.config/opencode` provider entry
  (`options.baseURL` → llmp) and drives 3 concurrent `opencode run` sessions with
  growing prompts; human-observed acceptance: TTFT drops on 2nd turn, `/stats`
  shows stable affinity, jaguar degradation matches §7.1 expectations.
- These scripts are manual/dev-gated (not CI); results recorded in
  `docs/acceptance-<date>.md`.

## 5. Documentation Deliverables

- `README.md`: what/why, build (both platforms), quickstart, full CLI reference
  (generated from `--help`), `/stats` field guide, ssh-tunnel recipe for remote
  servers, "how affinity works" explainer with the jaguar/taddy trace.
- `docs/design.md`: condensed from this plan (data model diagram included).

## 6. Definition of Done (v1 release gate)

1. `scripts/ci.sh` green: clang + gcc presets, all unit + integration suites,
   ASan/UBSan, `-Werror`.
2. `test_motivating_example` passes; conformance suite green against a REAL
   llama-server build (latest master) on the 3-instance local topology
   (run once per release).
3. OpenCode smoke (§4) passes with documented observations.
4. No TODO/FIXME in `src/` except `// FUTURE:` items cross-referenced from
   llmp-spec §12.

## 7. Agent Brief

You own `src/app/`, `tools/mockllama/`, `tests/integration/`, `scripts/`, docs.
mockllama is the shared dependency of proxy/llamacpp integration tests — land it
FIRST (it needs only `http` + `json`, so it can start at M2-end). Keep integration
tests independent of real llama.cpp behavior; the conformance run against real
servers is a release ritual, not a unit dependency.

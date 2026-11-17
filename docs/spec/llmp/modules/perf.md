# perf — self-tuning performance model (M6a)

Depends on: util, json. Depended on by: app (wiring), proxy (nullable pointer
for /stats merge), core/SelectionPolicy from M6c. Decision #30 (program),
#31 (curves), #33 (M6a shape). Plan: `self-tuning.md`.

## 1. Purpose

Turn per-request signals the proxy already relays (upstream `timings`,
llmp-measured TTFT/tps, llmp's own concurrency accounting) into per-backend,
per-concurrency-bin statistics that survive restarts (M6b) and later replace
static `speed=` hints (M6c+). M6a is **observe-only**: nothing routes on it.

## 2. Interface (contract)

See `src/perf/include/llmp/perf/perf.hpp` — the header is the normative
contract: `Sample`, `PerfModel::{Config, ingest, tps_at, snapshot_json}`,
`Ewma`. Discipline mirrors core/affinity: **no I/O, no clock reads** (`now`
injected), ONE internal mutex, short critical sections, never calls out while
holding it.

## 3. Semantics

- **Inputs per completed request** (from the extended `EvRequestDone`, §status
  C8): `tps`, `ttft_ms`, `tokens`, upstream `prompt_n`/`prompt_ms`/`cache_n`
  (`-1` ⇒ not reported), `k_admit`/`k_end` (active-slot counts at admit —
  including self — and at completion).
- **prefill_tps = prompt_n ÷ (prompt_ms/1000)** — `prompt_n` is already the
  uncached tokens evaluated this turn (live-fleet validated; plan §3).
- **cache_hit_ratio = cache_n ÷ (prompt_n + cache_n)**.
- **Concurrency attribution**: `k = clamp(round((k_admit + k_end)/2), 1,
  max_bins)`. Streams with `tokens < min_stream_tokens` or `tps ≤ 0` never
  bin (noise gate); other fields still record.
- **EWMA**: per (backend, stat, bin). `alpha = 1 − 0.5^(dt/half_life)`;
  slow (default 600 s) is the estimate; fast (60 s) is the drift witness.
  dt from injected timestamps; dt = 0 ⇒ α = 0 (idempotent redelivery-safe).
- **Confidence**: a bin/stat is *hot* at `samples ≥ min_samples` (default 20).
  Every consumer (M6c+) must fall back to the v0.1.1 formula when cold.
- **Drift**: with hot bins, `fast > slow·drift_ratio` or
  `fast < slow/drift_ratio` ⇒ `drift_suspect` (informational; surfaced in
  `/stats.perf` — alert emission is M6c scope). Recency already dominates
  automatically via the half-life; drift is a *report*, not a reset.

## 4. Rendering

`snapshot_json(now)` — the `/stats.perf` section AND the M6b persistence
serialization (single source). Stable key set; doubles rounded to 2 decimals
(view doctrine); bins listed only where `samples > 0`; backends sorted.

## 5. Wiring (app layer, M6a)

`app::PerfTap : status::StatusSink` — forwards `EvRequestDone` → `ingest()`;
the app composes it with the StatusModel on a `status::FanoutSink`. The proxy
`/stats` handler merges `snapshot_json` under key `"perf"` when the Deps
pointer is non-null (null ⇒ byte-identical v0.1.1 /stats — all existing
golden tests unaffected). mockllama gains the REAL llama.cpp `timings` keys
(additive alongside its `timing_ms`): `prompt_n`, `prompt_ms`, `cache_n`,
`predicted_n`, `predicted_per_second` (mock models 1 char = 1 token).

## 6. Tests

tests/perf/test_perf.cpp (fake clock): cold gate; per-k binning; half-life
exactness at dt = half_life (α = 0.5); short-stream noise gate; prefill and
cache-ratio math; drift suspect + recovery; snapshot key-set/rounding
golden; empty model. Integration (M6a wiring): done JSONL carries
`prompt_n`/`cache_n`; `/stats.perf` appears with populated bins after N mock
requests; `/stats` byte-identical when no PerfTap is wired. Integration
(M6b, test_state_file): shutdown-drain save only with `--state-save-interval
0`; ticker-cadence save while running; restart seeds values + counters while
weights age; URL-change and corrupt-file discard paths; no `.tmp` litter.

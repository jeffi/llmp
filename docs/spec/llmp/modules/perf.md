# perf — self-tuning performance model (M6a–M6e)

Depends on: util, json. Depended on by: app (wiring), proxy (nullable pointer
for /stats merge). core stays dependency-free: the speed tier consumes this
module through `core::MeasuredSpeedSource` (policy.hpp), which the APP
adapts — no core→perf link (decision #35). Decision #30 (program),
#31 (curves), #33 (M6a shape), #35 (M6c tiers). Plan: `self-tuning.md`.

## 1. Purpose

Turn per-request signals the proxy already relays (upstream `timings`,
llmp-measured TTFT/tps, llmp's own concurrency accounting) into per-backend,
per-concurrency-bin statistics that survive restarts (M6b). From M6c the
**speed tier** routes on hot `tps@1`; the **load tier** on `tps@k`/prefill/
gen-tokens (llmp-spec §7.1); the **cache tier** consumes the same oracle and
replaces the binary warm penalty where those reads price the trade
(decision #37); at the default
`--tune=off` the module is unwired from the serving path entirely — no tap,
no /stats section, no placement input; collection and consumption both
require a tier.

## 2. Interface (contract)

See `src/perf/include/llmp/perf/perf.hpp` — the header is the normative
contract: `Sample`, `PerfModel::{Config, ingest, tps_at, prefill_tps,
gen_tokens, drift_suspect, snapshot_json}`, `Ewma`. Discipline mirrors
core/affinity: **no I/O, no clock
reads** (`now` injected), ONE internal mutex, short critical sections, never
calls out while holding it. `tps_at` is the placement read (M6c+); it runs
under L3 via the app adapter — its short leaf lock is the sanctioned nesting
(llmp-spec §4.4 leaf rule). `prefill_tps(name)` and `gen_tokens` (M6d load
tier) are hot-gated exactly the same way.

## 3. Semantics

- **Inputs per completed request** (from the extended `EvRequestDone`, §status
  C8): `tps`, `ttft_ms`, `tokens`, upstream `prompt_n`/`prompt_ms`/`cache_n`
  (`-1` ⇒ not reported), `k_admit`/`k_end` (active-slot counts at admit —
  including self — and at completion).
- **prefill_tps = prompt_n ÷ (prompt_ms/1000)** — `prompt_n` is already the
  uncached tokens evaluated this turn (live-fleet validated; plan §3).
- **gen_tokens (M6d)**: deployment-WIDE mean generated length (every sample
  with `tokens > 0`), NOT per-backend — a per-backend mean would skew
  same-request comparisons (load tier's `tokens_est`). Snapshot: root-level
  `gen_tokens` object (`tokens`/`samples`/`hot`/`age_s`) alongside
  `backends`/`config`; the state doc carries it verbatim and stays `ver:1`
  (additive key — old and new binaries interop both ways).
- **cache_hit_ratio = cache_n ÷ (prompt_n + cache_n)**.
- **Concurrency attribution**: `k = clamp(round((k_admit + k_end)/2), 1,
  max_bins)`. Streams with `tokens < min_stream_tokens` or `tps ≤ 0` never
  bin (noise gate); other fields still record.
- **EWMA**: per (backend, stat, bin). `alpha = 1 − 0.5^(dt/half_life)`;
  slow (default 600 s) is the estimate; fast (60 s) is the drift witness.
  dt from injected timestamps; dt = 0 ⇒ α = 0 (idempotent redelivery-safe).
- **Confidence**: a bin/stat is *hot* at `samples ≥ min_samples` (default 20,
  CLI `--tune-min-samples`). Every consumer (M6c+) must fall back to the
  v0.1.1 formula when cold. Slow-EWMA half-life: `--tune-half-life`.
- **Drift**: with hot bins, `fast > slow·drift_ratio` or
  `fast < slow/drift_ratio` ⇒ `drift_suspect` — surfaced in `/stats.perf`
  and exposed to the app as `PerfModel::drift_suspect(name)`; since M6c the
  app tap edge-triggers `EvAlert(perf_drift_suspect)` (Warn rising edge,
  Info recovery, debounced per backend IN THE TAP — the model stays a pure
  report). Recency already dominates automatically via the half-life; drift
  is a *report*, not a reset.

## 4. Rendering

`snapshot_json(now)` — the `/stats.perf` section AND the M6b persistence
serialization (single source). Stable key set; doubles rounded to 2 decimals
(view doctrine); bins listed only where `samples > 0`; backends sorted.

## 5. Wiring (app layer, M6a–M6d)

`app::PerfTap : status::StatusSink` — forwards `EvRequestDone` → `ingest()`
and edge-triggers the drift alert (above); the proxy composes it with the
StatusModel on a `status::FanoutSink`. **Tier gate (decision #35):** both
tap and `/stats` pointer are wired only at `--tune != off` — at off the
events flow to the StatusModel alone and `/stats` is byte-identical to
v0.1.1 (all existing golden tests unaffected). The speed tier additionally
gets `app::PerfSpeedSource` — the ~5-line adapter that presents
`tps_at(name, 1, out)` as `core::MeasuredSpeedSource` to
`core::TunedPolicy`; the load tier gets `app::PerfPlacementOracle` — the
same-shape adapter presenting `tps_at(name, k, out)`/`prefill_tps`/
`gen_tokens` as `core::PlacementOracle` to `core::LoadPolicy` (llmp-spec
§7.1). mockllama gains the REAL llama.cpp
`timings` keys (additive alongside its `timing_ms`): `prompt_n`, `prompt_ms`,
`cache_n`, `predicted_n`, `predicted_per_second` (mock models 1 char = 1
token).

## 6. Tests

tests/perf/test_perf.cpp (fake clock): cold gate; per-k binning; half-life
exactness at dt = half_life (α = 0.5); short-stream noise gate; prefill and
cache-ratio math; drift suspect + recovery; snapshot key-set/rounding
golden; empty model. Integration (M6a wiring): done JSONL carries
`prompt_n`/`cache_n`; `/stats.perf` appears with populated bins after N mock
requests; `/stats` byte-identical when no PerfTap is wired. Integration
(M6b, test_state_file): shutdown-drain save only with `--state-save-interval
0`; ticker-cadence save while running; restart seeds values + counters while
weights age; URL-change and corrupt-file discard paths; no `.tmp` litter;
stray-`.tmp` load survival.
Integration (M6f, test_persist_bindings): `--persist-bindings` writes the
hash-only `bindings` array (ver stays 1) and restart REPLAYS a binding —
proved against FLIPPED speed hints, so placement could only reach the
original box via the reloaded index; `age_s + gap ≥ --session-ttl` drops a
disk-stale row at load (survives into the SAVE — the drop is the filter's,
not the sweep's); a boot WITHOUT the flag ignores the array (index empty,
plain placement decides).
Integration (M6c, test_perf_observations + test_tune_placement): default
`--tune=off` leaves NO `/stats` perf section (and no alerts) while the done
record keeps its fields; observe routes hint-only even with a hot contrary
bin; speed flips placement to the box whose hint beats the leader's hot
measurement, then keeps it on its own hot truth; unit (test_tuned_policy):
cold ⇒ exact static math; hot replaces only the prior (penalty multiplies
the measured value); nonpositive/declining source falls back; no oracle read
for filtered candidates. Drift (test_perf_observations): `--speed-after`
mock flip ⇒ snapshot `drift_suspect` + exactly ONE Warn `EvAlert` on the
rising edge (repeat-request spam guard; recovery rule pinned by unit).
Load tier (M6d, test_perf + test_tune_load): `gen_tokens` global gate/value,
`prefill_tps` per-backend hot gate, snapshot root key + age-rebased
round-trip and staleness; end-to-end the busy FLAT box keeps traffic where
tune=speed spreads it, and the reciprocal box's collapsed tps@2 moves it
away (mock `--load-curve`). Cache tier (M6e, test_cache_policy +
test_tune_cache): penalty dropped exactly where priced (unit); end-to-end a
capacity-evicted bound session spills onto a foreign-held fully-measured box
at `--tune=cache` while `--tune=load` keeps it penalized.

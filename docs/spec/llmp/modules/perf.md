# perf — self-tuning performance model (M6a–M6e, M7)

Depends on: util, json. Depended on by: app (wiring), proxy (nullable pointer
for /stats merge). core stays dependency-free: the speed tier consumes this
module through `core::MeasuredSpeedSource` (policy.hpp), which the APP
adapts — no core→perf link (decision #35). Decision #30 (program),
#31 (curves), #33 (M6a shape), #35 (M6c tiers), #39 (M7 measured tier).
Plan: `self-tuning.md`; M7 program: llmp-spec §7.1 measured tier.

## 1. Purpose

Turn per-request signals the proxy already relays (upstream `timings`,
llmp-measured TTFT/tps, llmp's own concurrency accounting) into per-backend,
per-concurrency-bin statistics that survive restarts (M6b). From M6c the
**speed tier** routes on hot `tps@1`; the **load tier** on `tps@k`/prefill/
gen-tokens (llmp-spec §7.1); the **cache tier** consumes the same oracle and
replaces the binary warm penalty where those reads price the trade
(decision #37); from M7 the **measured tier** adds the posterior (§7.1,
decision #39) — a Kalman belief over each backend's solo rate that fills the
bins' cold spots and answers `measured_rate` under a trust gate. At the default
`--tune=off` the module is unwired from the serving path entirely — no tap,
no /stats section, no placement input; collection and consumption both
require a tier.

## 2. Interface (contract)

See `src/perf/include/llmp/perf/perf.hpp` — the header is the normative
contract: `Sample`, `PerfModel::{Config, ingest, tps_at, prefill_tps,
gen_tokens, drift_suspect, snapshot_json}`, `Ewma`; M7 adds
`{set_measured_hint, set_measured_class, observe_activity, observe_scoreboard,
measured_rate}`. Discipline mirrors
core/affinity: **no I/O, no clock
reads** (`now` injected), ONE internal mutex, short critical sections, never
calls out while holding it. `tps_at` is the placement read (M6c+); it runs
under L3 via the app adapter — its short leaf lock is the sanctioned nesting
(llmp-spec §4.4 leaf rule). `prefill_tps(name)` and `gen_tokens` (M6d load
tier) are hot-gated exactly the same way. The M7 reads are the same shape:
`measured_rate` is a short leaf read under L3; `observe_*` arrive from the
app ticker (T3), which owns the clock the model never reads.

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
- **Measured posterior (M7, decision #39)**: per backend, a scalar Kalman
  belief over `mu = ln(solo tps)` with variance `s2`. Prior `N(ln(speed
  hint), (ln 2)²)` from `set_measured_hint` (or the class mean, §7.1);
  random-walk prediction `s2 += (ln 2)²/1800 · dt` at every update, so
  silence regrows uncertainty. Observations fuse in log space
  (`K = s2/(s2+R)`): **O1** — every `ingest` sample that bins, inverted to
  solo through the current concurrency ratio (`z = ln(tps) − ln ratio(k)`,
  `R = ln(1.4)²`, plus `(ln 2)²` when `k > 1` with no curve fit: the 1/k
  assumption is unverified there); **O2** — scoreboard deltas
  (`observe_scoreboard`): `Δoutput ÷ Δdecode` over the interval since the
  last moved read — per-slot seconds, so it IS a per-slot decode rate —
  inverted to solo through the curve ratio at the k̄ integrated from
  `observe_activity` (k̄ < 1 ⇒ no attribution ⇒ the sample is discarded),
  weighted `R = ln(1.4)² / max(1, Δtokens/64)`; a counter DECREASE resets
  the baseline (restart), never a negative sample. **Trust** is computed
  at read: `n_eff = (ln 2)²/s2 ≥ 5` (Schmitt: a trusted estimate holds to
  3) and age ≤ 300 s — `measured_rate` false otherwise, and core falls
  back to the cold prior verbatim (§7.1 doctrine). **Curve layer**: the
  ratio `r(k)/r(1)` is a piecewise power law fitted in log-log over the
  HOT bins (knot at the backend's `slots=`, α₁/α₂ clamped to [0, 2]);
  no fit ⇒ `1/k`, the §7.1 cold prior itself. Classes (`set_measured_class`)
  pool the fit; `pool_level=true` (explicit `class=`) additionally centers
  the level prior on the class mean — a /props fingerprint match pools
  shape only.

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
§7.1). The measured tier extends that adapter with `rate_estimate` (the
posterior read — one adapter, one oracle pointer, §7.1 reads hot bins
before consulting it) and hands `core::MeasuredPolicy` to the Router.
**M7 ticker duties** (T3, only at `--tune=measured`): push
`observe_activity` per tick from the Router gauge (the k̄ integrator for
O2); push `observe_scoreboard` when a backend's `/metrics` totals moved
(held while that backend has a probe in flight — the probe decodes at a
k̄ that excludes itself); assign classes (`set_measured_class` with
`pool_level=true` for an explicit `class=`, and once per healthy epoch
a fingerprint-derived class — build/model/n_ctx/slots from the props
cache — with `pool_level=false`); and run the **probe scheduler**: a
healthy, IDLE (active == 0), untrusted backend gets one synthetic decode
completion (`--probe-tokens`) every `--probe-interval` on the dedicated
probe connection (the `--erase-on-evict` POST's transaction shape,
bounded by `--probe-timeout`, attributed solo `k=1` only when the
active pair around the transaction both read zero, ingested as an
ordinary `Sample` — and counted in the `probing` ledger the `/stats`
pull renders (§5.3: in no other total). mockllama gains the REAL llama.cpp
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
Measured tier (M7, decision #39). Unit (`tests/perf/test_measured.cpp`, fake
clock): prior seeding from the hint and the class mean; Kalman convergence on
steady input and the exact n_eff/Schmitt trust flip at 5 and 3; age demotion
and the optimism-reprobing loop (σ regrows at the pinned process-noise rate);
O2 fusion (k̄ integration, token-mass weighting, restart baseline reset, the
probe-in-flight hold lives APP-side and is pinned by integration); curve fit
recovers `--load-curve flat` (α≈0) and `reciprocal` (α≈1) from binned truth
and extrapolates k>slots with α₂; class shape pooling puts a sibling's fit on
a cold box while its own level stays its own; snapshot `measured` keys +
load_json round-trip with age discount, absent-key ignored both directions.
Integration (`test_tune_measured`): the O1+posterior flip against
`--tune=cache` (measured trusts a 6-sample box the 20-sample hot gate still
ignores); the O2 reach (sub-noise-gate completions invisible to bins still
move the belief through the scoreboard); compaction-time migration (§6.5 —
a rewritten prompt re-binds to the faster box); the between-turns veto
(`--speed-after` degrades the bound box: sustained margin moves the session,
cooldown holds the next move, `--migrate-margin 0` never moves it);
`test_probing`: an idle untrusted box gets probed at cadence, the ledger
appears in `/stats`, its decodes touch NO other total, and trust returns.

# perf — self-tuning performance model (M6a–M6e, M7)

Depends on: util, json. Depended on by: app (wiring), proxy (nullable pointer
for /stats merge). core stays dependency-free: the speed tier consumes this
module through `core::MeasuredSpeedSource` (policy.hpp), which the APP
adapts — no core→perf link (decision #35). Decision #30 (program),
#31 (curves), #33 (M6a shape), #35 (M6c tiers), #39 (M7 measured tier),
#40 (M7.1 tuning audit).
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
bins' cold spots and answers `measured_rate` under a trust gate; from M7.1 the
same tier keeps the **audit** (llmp-spec §5.6 "The tuning audit", decision #40)
— where its rates came from, which evidence it refused, how honest its σ was,
and a QUOTE of what the naive policies would have charged for the same traffic.
At the default
`--tune=off` the module is unwired from the serving path entirely — no tap,
no /stats section, no placement input; collection and consumption both
require a tier.

## 2. Interface (contract)

See `src/perf/include/llmp/perf/perf.hpp` — the header is the normative
contract: `Sample`, `PerfModel::{Config, ingest, tps_at, prefill_tps,
prefill_floor, gen_tokens, drift_suspect, snapshot_json}`, `Ewma`; M7 adds
`{set_measured_hint, set_measured_class, observe_activity, observe_scoreboard,
measured_rate}`; M7.1 adds the audit's four entry points —
`{TunePlacement, note_tune_placement, note_tune_done_quote, note_tune_migrated,
TuneNote, drain_tune_notes}` — every one of them a no-op below
`Config::measured`, which is the tier freeze expressed in this module. Discipline mirrors
core/affinity: **no I/O, no clock
reads** (`now` injected), ONE internal mutex, short critical sections, never
calls out while holding it. `tps_at` is the placement read (M6c+); it runs
under L3 via the app adapter — its short leaf lock is the sanctioned nesting
(llmp-spec §4.4 leaf rule). `prefill_tps(name)` and `gen_tokens` (M6d load
tier) are hot-gated exactly the same way; #41 adds `prefill_floor(name)` —
false below `Config::measured` and gated harder at it, the contract the header
spells. The M7 reads are the same shape:
`measured_rate` is a short leaf read under L3; `observe_*` arrive from the
app ticker (T3), which owns the clock the model never reads. The audit writes
arrive from the app's status tap on WORKER threads (a placement stamp is
forwarded while the request that made it is still being served) and the one
edge-drain, `drain_tune_notes`, belongs to T3 alone: the transitions are stored
as mirrors inside the model, so a `/stats` read never consumes an edge that
someone else was supposed to print.

## 3. Semantics

- **Inputs per completed request** (from the extended `EvRequestDone`, §status
  C8): `tps`, `ttft_ms`, `tokens`, upstream `prompt_n`/`prompt_ms`/`cache_n`
  (`-1` ⇒ not reported), `k_admit`/`k_end` (active-slot counts at admit —
  including self — and at completion).
- **prefill: the ratio was a MIX, so the measured tier fits two parameters
  (decision #41).** The defect this bullet used to record as *not fixed*: `prompt_ms`
  carries a per-turn floor — cache lookup, batch admission, first token — so the
  ungated ratio `prompt_n ÷ (prompt_ms/1000)`, fed every sample with `prompt_n > 0`,
  converged on the workload's prompt-length MIX (median 289 tok/s on the live fleet),
  overcharging core's `t_pre` most where there is most to re-prefill, while a full hit
  was charged `t_pre ≈ 0` for a floor the box spends anyway. Both errors biased toward
  cache glue. THE MEASUREMENT, from the fleet's own JSONL and nothing else
  (`scripts/prefill-fit.py`, an OLS of `prompt_ms ≈ f + prompt_n/r` WITH intercept, per
  backend and population; the reader itself is pinned against known truth by
  `--self-test`): 25 of the 26 fittable cold/warm populations across four logs carry
  intercepts of **252–1,145 ms** — the floor is real, not a mix artifact. jaguar's cold
  fits sit at R² ≥ 0.997 with rates ≈5,000 tok/s where the ratio estimator said 269–877
  all-sample; taddi's clean warm fits reach 1,228–1,298 where the ratio said 104–254 —
  and the true rates exceed even the ratio's `prompt_n > 500` medians (944–1,538 and
  438–935), which is what KILLED the gate-only fix: gating the feed to long prompts
  still learns from a floor-contaminated population, buying part of the overcharge
  back and never the rate. A single operator constant died the same way: floors are
  per-box — 0.34–0.86 s on jaguar against 0.53–1.15 s on taddi, so the "~0.33 s" this
  paragraph once cited was jaguar's cold low end read as a law (and a single constant
  cannot price a trade per box). The three `class=taddi` siblings agree within ~10% on
  solid fits (~15% where thin): the floor dimension confirms class pooling. WHAT THE
  TIER DOES NOW, measured tier only: `prefill_tps` answers the fitted rate (no ratio
  fallback — an unfitted fit says false and the caller owns the fallback, because the
  fallback's number IS the defect), `prefill_floor` answers the fitted intercept in
  seconds, and the fit is five exponentially-discounted sufficient statistics fed from
  the ratio Ewma's own guard (`feed_fit_locked`), derived at read by the normal
  equations (`derive_fit_locked`) behind the gate ladder `min_samples` / ×2 / ×4
  (`PerfModel` ctor; explicit config outranks). A fit with negative intercept,
  non-positive slope or a zero-variance `prompt_n` cloud is DENIED, never
  clamped-and-answered: the live logs produced a cold fit of −2,467 ms at n=5 (thin
  leverage, reported negative by the fit tool on purpose) — a negative floor would
  SUBSIDISE moving, so a score must never see one. Below `--tune=measured` everything
  here is byte-frozen: `bp.prefill` keeps being fed at every tier, `prefill_tps` is
  the ratio path verbatim, `prefill_floor` answers false, and no fit key renders. THE
  FLOOR IS NOT: not a queue measure (it is what one turn pays inside `prompt_ms`, not
  what waiting costs — mockllama's separate `--prefill-ms` is slot-OCCUPANCY
  simulation, a name collision documented three times over in the mock), not
  comparable across boxes with different `--cache-ram` (the intercept bundles THIS
  box's cache lookup and admission economics — a floor is box-local evidence, never a
  budget for a neighbour), and the estimator has NO k term: a prefill that ran beside
  a sibling decode sits above its own line, so a busy window reads floor high and rate
  low — measured, not theorised: 1216b's jaguar warm fit moved 356 ms/1,961 tok/s at
  22 samples to 684 ms/4,222 at n=129 once 11–17 k-token concurrent turns gave it
  leverage. Floor+rate cannot see k; that is an accepted limitation, recorded here so
  the next residual plot is a confirmation and not a discovery. The reader sees what
  the tier holds: `/stats` `perf.prefill` carries `floor_ms`/`n`/`fitted` and the five
  sums at the measured tier, and TURN-LEVEL points there rather than at a constant.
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
- **The audit (M7.1, decision #40)** — three things the model learns about
  ITSELF, all gated on `Config::measured` and all stored under the same L9:
  - **Provenance and refusal** (`Measured::Audit`): every fusion counts its
    witness channel (`client` = a binned O1 sample, `probe` = an O1 sample the
    ticker synthesized, `scoreboard` = an O2 delta), and every DISCARDED
    observation counts the reason (`noise_gate` = too short to measure,
    `unattributed` = k̄ read 0 so the sample's concurrency is unobserved,
    `counter_resets` = the backend's counters went backwards). The refusals are
    the point: "knows nothing because the traffic is 3 tokens long" is a
    different statement from "knows nothing", and the two output-length
    histograms (`len_used`/`len_rej`, the six buckets llmp-spec §5.6 lists) say
    which traffic produced which. Per-bin `len_sum/len_n` give
    `tps_by_k[].avg_out`, so a bin's number
    carries the length it was measured at. Provenance is a MARKER, not an
    inference: `Sample::probe` is set by the one producer that synthesizes a
    sample (the ticker's probe path) and never by the pipeline, which builds
    samples from `EvRequestDone` — so client traffic cannot be miscounted as a
    probe, nor a probe claimed as evidence the fleet's own work produced.
  - **Calibration** (`Audit::cal_*`): each fusion records its innovation
    `ν = z − μ_pred` and the variance the belief predicted for that error
    BEFORE the update eats it. Pooled across backends, mean ν gives the
    systematic bias (`bias_pct = (e^ν̄ − 1)·100`) and mean ν² over mean
    predicted variance gives consistency (≈1.0 = the σ it reports is the σ it
    lives). This is free — no probes, no shadow policy, no second filter — and
    it is the one comparison in the whole audit that needs no belief to be
    meaningful. The FIRST fusion counts: predicting the prior and then seeing
    reality is exactly the prediction this tier is built on.
  - **Placement ledger + quote** (`Tuning`): `note_tune_placement` counts the
    stamped decision (via, both divergences) and parks its three prices against
    the session; `note_tune_done_quote` turns a completed request's REAL token
    count into predicted milliseconds for each world (`tokens ÷ price`) and
    drops the stash. A session that never completes, or completes after the
    bounded FIFO (512, oldest evicted) moved on, contributes nothing — the
    quote prices the requests it can match and says how many tokens that was.
    `note_tune_migrated` counts the veto's moves; `drain_tune_notes` reports
    the two transitions the ticker turns into `trust`/`fit` events (trust
    crossing the gate in either direction; a curve appearing, disappearing, or
    shifting more than 0.25 total slope), edge-triggered off stored mirrors so
    an unobserved backend never re-announces the same fact and a `/stats` poll
    never eats one.

## 4. Rendering

`snapshot_json(now)` — the `/stats.perf` section AND the M6b persistence
serialization (single source). Stable key set; doubles rounded to 2 decimals
(view doctrine); bins listed only where `samples > 0`; backends sorted.

M7.1 adds four things, every one of them existing only at `--tune=measured`
(the same existence rule as `measured` itself — a lower tier's document is
byte-identical to v0.5.0's): `tps_by_k[].avg_out` on a bin that has samples;
`measured.band_lo_tps` / `band_hi_tps` / `confidence` (`exp(μ±σ)` projected to
`now`, and `reliable`/`learning` from the SAME trust gate placement consults, so
the panel and the router cannot disagree); `audit` (`samples{client,probe,
scoreboard}`, `rejected{noise_gate,unattributed,counter_resets}`,
`lengths_used`/`lengths_rejected` — emitted whenever ANY evidence or refusal
exists, which includes a backend with no belief at all, whose whole story is
what was thrown away); and the root `tuning` object (`placements{total,hot,
belief,prior}` — CHOICES only: a kept binding is priced on the JSONL with `keep`
and is deliberately not counted here, so this ledger keeps answering how often the
tier had to decide rather than how often it billed; `migrations`,
`disagreement{hint,roundrobin}`,
`trust{trusted,believed}`, `calibration{n,bias_pct,consistency}` when any fusion
has happened, `quote{tokens,tok_s{tuned,hint,roundrobin}}` once anything has
been priced). Field-by-field meaning: llmp-spec §5.6. `band_*` and `confidence`
and `n_eff`/`trusted` are all PROJECTED to `now` at read time — age prices
uncertainty, and a belief that reads staler than placement thinks it is would be
two audits. Trust standing counts only backends that HAVE a belief: a box with
no belief is unseen, not "learning", and putting it in the denominator would let
a tuner look trustworthy by measuring nothing. `avg_out`/`audit`/`tuning` ride
into the state file because it is this same document, and are ignored on load
(`ver:1`): the audit's durability is the JSONL stream, not the restart cache.
#41's fit keys (`perf.prefill.{floor_ms,n,fitted,sx,sy,sxx,sxy}`, §3) follow the
same doctrine the other way: emitted only at `--tune=measured`, and there they DO
ride the state file — unlike the audit, the fit is evidence, and `load_json`
discounts each sum by the age half-lives so the derived rate and floor survive a
restart age-invariant while confidence decays.

## 5. Wiring (app layer, M6a–M6d)

`app::PerfTap : status::StatusSink` — forwards `EvRequestDone` → `ingest()`
and edge-triggers the drift alert (above); the proxy composes it with the
StatusModel on a `status::FanoutSink`. Since M7.1 the tap reads two more of the
events it already sits on, so the ledger accumulates from exactly the records
the operator's JSONL carries and never from a second channel that could
disagree with the log: `EvRequestStart` with a stamp → `note_tune_placement`,
and the `done` that knows the real token count → `note_tune_done_quote`
(decision #40). The Router's sink is now the same composition
(`FanoutSink{StatusModel, PerfTap}` at any tuned tier, the bare StatusModel
below it) — because the migration veto fires in core, and one emit that reaches
both targets is what keeps `/stats.perf.tuning.migrations` and the stream's
`migrate` records the same fact counted once. **Tier gate (decision #35):** both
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
pull renders (§5.3: in no other total). Which route that decode rides
is the adapter's discovery, not the ticker's knowledge (v0.5.2, llamacpp
§3); the ticker's one added duty is to check `Adapter::probe_unsupported()`
BEFORE its cadence gate, so a backend with no probeable route is never
asked again — and because an ask that never reached the wire is not an ask,
the adapter counts one per question, not one per candidate POST.
Two M7.1 duties are the ticker's as
well: every probe emits `EvTuneProbe` — INCLUDING a probe whose sample was
discarded (a raced active pair, a timeout), because a record that lists only
the measurements it kept is a brochure and not an audit — and every tick drains
`drain_tune_notes()` and emits the returned `trust`/`fit` events, which is the
only place those edges leave the model (T3 alone, so a `/stats` poll can never
consume a transition nobody printed). mockllama gains the REAL llama.cpp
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
stray-`.tmp` load survival. Prefill fit (#41, test_prefill, fake clock): the
derive is mirrored op-for-op on the decayed sums and demanded bit-identical; the
denial rules get their own arithmetic (a −500 ms intercept denies BOTH reads, an
exact-zero floor answers 0.0 s — no floor is a truth, not a defect); zero-variance
and underflow guards; the gate ladder walked at one instant (30 answers the rate and
denies the floor, 40 opens it, 19 answers neither with the ratio EWMA hot — the
no-fallback rule visible in the row); the freeze as a substring scan; snapshot→load→
snapshot byte-exact in the prefill area with one half-life of age halving every sum
(the floor goes cold before the rate); and the defect's fix pinned — a live-fleet
cold/warm mix lands the fit inside 10% of the truth while the ratio on the
identical samples answers a few hundred tok/s for a box that prefills at 5,000
(the /stats row renders both, because the gap between them IS the defect).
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
Audit (M7.1, decision #40). Unit (`tests/perf/test_perf_audit.cpp`, fake
clock): the freeze as a SUBSTRING scan — one off-model and one on-model run the
identical traffic and decisions, and the off snapshot contains no `tuning`,
`audit`, `confidence`, `band_lo_tps`, `avg_out`, `lengths_used`, `calibration`
or `quote` while every audit entry point is a silent no-op (counting is gated
too, because the ledger is the render source); provenance counts the three
witness channels apart with `Sample::probe` the only discriminator; refusals
(the noise gate counts AND lands in the rejected length histogram, k̄ = 0
discards, a counter decrease resets) leave the bins themselves untouched;
calibration is mirrored op-for-op against an independent Kalman replica (bias
positive when the truth outruns the prior, consistency < 1 while the belief is
too sure of itself, `round2` exact); the quote prices each world from
tokens ÷ price, skips a `done` with no stash and a stash with no `done`, and
caps at 512 sessions FIFO; the trust drain fires once per crossing, with the
Schmitt floor crossing at ≈255 s of SILENCE — before the 300 s age gate, so the
`trust lost` record names the gate that actually fired; the fit edge fires when
a curve appears (and an unpopulated knot continues the shape, α₁ = α₂); `audit`
appears only once there is evidence or a refusal to report. Integration
(`test_audit_measured`, real binaries, RUN_SERIAL): a 100-vs-10 truth / 10-vs-100
hint fleet proves the audit tells the truth — every measured `start` carries
`tune`, the loud hint's box is named as the alternative the measured box beat
(`div_hint` with `runner` and a cheaper `alt_hint`), the fleet ledger counts the
placements and the disagreement, and the quote prices the hint's world far below
the tuned one; the same fleet one flag down (`--tune=cache`) emits no `tune`,
`probe`, `trust`, `migrate` or `fit` record and grows no `tuning`/`audit`/band
key in `/stats` while placement stays loyal to the hint; a box NO traffic touches
gets believed by being ASKED, with `probe` and `trust` on the stream and the
provenance ledger crediting the probe while `requests` stays 0; a move the
veto makes lands as a `migrate` record with the ratio that fired it and a
matching `tuning.migrations`; and the probe's ROUTE (v0.5.2) is exercised on
the two real route tables — a backend with no completion surface is still
believed (`probe ok` on the stream, `probing.ok` in `/stats`, not one `404`
anywhere in the log) while a backend that generates NOWHERE writes one
`no probeable route` record and then nothing at all for the next two and a
half intervals, its `probing.requests` frozen at 1 and its belief never
formed — while its neighbour, on the same scheduler, is asked, adopts the
answer and reaches its trust gate (the silence is the latch, not a dead
ticker; and a neighbour whose belief became trusted correctly stops being
asked, which is why the pin is the trust record rather than a probe count).

The audit has an OFFLINE reader, and it exists because the audit's two numbers
are not the same quantity. `scripts/tune-check.py` pairs a stamped `start` with
its `done` and asks whether the tier's belief matched the box — but §7.1's score
is `tokens_est ÷ (tokens_est÷tps + t_pre + t_que)`, the rate of the WHOLE TURN
(times `exp(C·σ_log)` when belief-priced), while `done.tps` is the backend's
DECODE rate. So `tps` beating `price` is arithmetic on any fleet that prefills,
and a checker that called it optimism would be reporting its own units error —
as would one that "fixed" it by inverting the discount, because `t_pre` is
llmp's bytes÷4 estimate of the prefix ITS affinity index matched, which is not
the prefill the box actually paid (its `prompt_ms`, the only prefill the log
carries): on a prefix-caching box the two differ several-fold. What the log
DOES support is a theorem — overhead is positive, so `price ≤ tps` and
equality holds only on an all-cached idle box — and the tool reports the belief
as that bound, with the inference-free comparisons kept separate: probe tok/s
versus `k_admit == k_end == 1` tok/s (the quiet box against the busy one, no
inference in either), `price` versus `tokens ÷ dur_ms` (turn over turn), and α̂
from realized r(k) against the tier's own last `fit` record, which is the one
curve verdict obtainable from traffic alone. `tokens_est` is not stamped either,
so it is reconstructed per decision from the log's own prior completions rather
than assumed (`--tokens-est` asserts it; `--sigma` removes the optimism
multiplier using the σ `/stats` publishes). Read the trend table before the
pooled ones: a log that contains a cold start averages the estimate's own
education into its bias, and a converged tier gets accused of prices it no
longer charges.

A THIRD MULTIPLIER sits inside `price` and dominates a busy fleet: §7.1's warm
reservation post-multiplies the finished score by `--warm-penalty` (0.25) while a
backend holds ANOTHER session's cache inside `--cache-reserve` (600 s). The log
stamps the product and never the factor, so a reader that ignores it reports the
RESERVATION as a belief bias — and on a box with more slots than the fleet has
sessions that is not an edge case but the ordinary state, which the trend table
inherits: a shift in how contended the fleet is reads as a belief "diverging".
`warm_holder` is the session of a box's most recent admit or release, which is what
`start` and `done` records ARE, so the reader rebuilds the factor from the stream and
divides it out before inverting anything (`--warm-penalty 1` leaves it in, and
`--cache-reserve` must match what the proxy was told). Two limits travel with the
reconstruction: who held a box before the log opened is unknowable, and a release
that emitted no `done` moved the holder silently. Both are counted and printed, as is
each table's share of penalty-priced rows — a group at 100% is a group whose stamped
price says nothing at all about the rate beneath it. A trend needs samples per window
too, so a box whose windows hold a couple of completions is told to stay quiet rather
than handed a verdict about losing touch.

Filling that audit on real hardware is `scripts/load-gen.py`, and it exists because
the tier's own evidence is shape-sensitive in ways a mock fleet cannot supply: the
concurrency curve needs several k values actually LIVED (a phase plan walks the
in-flight count so each priced k gets traffic), the noise gate needs short
completions to be seen discarding them, and the prefill term needs prefix reuse — a
growing conversation resolves to the same digest-derived session (§6.4), which is
what makes `cache_n` and `bind reason=prefix` appear at all. Its manifest carries
the client-side `usage.prompt_tokens_details.cached_tokens` and the backend's
`timings`, and the placement the proxy returned in `X-LLMP-Backend`, so the box's own
accounting sits beside the tier's byte-based estimate of the same fact — the
comparison the reader's bound cannot make on its own, at the granularity of one
request rather than one pooled table.

A BIN IS NOT ITS ADMIT COUNT, and a reader must not let one stand for the other.
Placement prices a box at the occupancy of the request being admitted
(`tps_at(b, b.active + 1)`), while §3 credits a completion's rate to
round-half-up mean of the occupancy at admit and at release, clamped to
`max_bins`. Both are correct — the first is the next request's reality, the second
is when a rate was actually earned — but they are different populations, and a
table grouped by `k_admit` therefore charges bin k with turns that fed a different
bin while comparing its priced rows against turns that did not live at k. A crowded
box amplifies this: turns that drain into a bin read fast and turns that crowd out
of it read slow, so a k-table row can flatter the tuner or frame it depending on the
phase the log happened to catch. The reader answers this by printing both groupings
and a `bin=` column (the share of an admit-k group whose rate really landed in that
bin), and by treating only a ratio that survives BOTH tables as a finding about
α. What remains irreducible is stamped, not guessed: `price` does not decompose its
terms, so `tokens_est` stays reconstructed by the reader and the bin index a decision
used stays implicit in the log.

MOST OF A CACHING FLEET'S TRAFFIC WAS NEVER A CHOICE. A session admitted back to the box
its binding already pointed at was billed at that box's score without contesting
anything, and until that admit wrote a record the reader could only report the fleet's
minority of decisions — on a 30-minute live run, 260 of 266 long-prefix requests left no
priced admit behind. So `tune.keep` exists, the reader splits chosen from kept, and two
readings follow. A kept row's `held` share says something a chosen row's does not: a
binding is a promise that this session's cache is on that box, so a kept row marked held
means another session's admit or release was the most recent thing that box did. And a
kept row stamped no baseline, so it cannot appear in QUOTED and must never be counted as
agreement with the naive policies. A log from a build without the flag is not a fleet
that made only choices: the reader says the evidence is missing rather than letting an
empty table read as a result.

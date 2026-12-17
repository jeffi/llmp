# TODO

## What this file is for

Each entry is **one package of work for one session** — a thing we have decided we want,
written so a fresh session (or a fresh agent) can start from it without re-deriving it.

* **Append anything we discover but are not doing now.** If a task uncovers a real defect,
  a missing signal, or a question that deserves its own session, it goes here with the
  evidence that raised it, and the session moves on. This file exists so the discovery is
  not lost and the session is not scattered.
* **Do not work the list.** A session works its own task; it may *edit* an entry (sharpen
  the gap, note what it found, mark it done) but it does not pick the next item.
* **What is not for here.** Bugs with a reproduction go in GitHub issues (the tracker is at
  zero today — every one of #1, #2, #11, #12, #14 is closed). Spec-level future hooks go in
  `docs/spec/llmp/llmp-spec.md` §12, which remains the contract; this file is the queue of
  work we have *chosen*, not the universe of work that is *possible*.
* **An entry states what already exists**, with `file:line`, before it states a gap. Half of
  a session's cost is rediscovering that a thing is already built — llmp's measured tier,
  class pooling and state persistence have all been asked for twice already.
* **Done means shipped**: merged to `main`, tagged, CI green on all three runs. Remove the
  entry in the release commit that ships it, or mark it `SHIPPED v0.x.y` if the prose is
  worth keeping as history.

Status words: `unmeasured` (needs a measurement before anyone may propose a fix) ·
`floor real — open` (the step-0 measurement that gated the decision has run, and the entry
records what it found: the fix may now be proposed, and the verdict is part of the status
word because the plan below it branches on that answer) ·
`open` (ready for a session) · `partial` (something exists; the gap is named) ·
`shipped, default off` or `shipped, in use` (built and correct; the work left is a default, a
window, or a decision) ·
`blocked on operator` (needs the live fleet, a decision, or both) ·
`answered, fence to write` (the mechanism is identified and measured; what remains is a test that
pins the behaviour so a future change cannot regress it silently — not a fix).

---

## Measured model

### #41 — Price the prefill term honestly (the `prompt_ms` floor) · `floor real — open`

**Ask.** Stop overcharging re-prefill, which is currently biasing placement toward cache
glue on a caching fleet.

**Exists today.** `core` prices a candidate's re-prefill as `t_pre = uncached_tok / pt`
(`src/core/src/policy.cpp:128-152`), and `CachePolicy` drops the §7.1 warm penalty for a
candidate only when that estimate is hot (`policy.cpp:165-167`). `prefill_tps` is the EWMA
of the ratio `prompt_n ÷ (prompt_ms/1000)` fed by **every** sample with `prompt_n > 0`,
ungated (`src/perf/src/perf.cpp:160-168`). `docs/spec/llmp/modules/perf.md` §3 records the
consequence as a known limitation, deliberately *not* fixed.

**Gap.** `prompt_ms` carries a per-turn floor (~0.33 s measured on a live box: cache
lookup, batch admission, first token), so the ratio is a rate only where `prompt_n` is
large. The estimate converges on the workload's prompt-length mix (median 289 tok/s where
real turns run 737), which inflates the price of moving against staying warm — the exact
trade §7.1 replaced the binary penalty to price — and a full cache hit is charged `t_pre ≈
0` while the box spends the floor anyway. Both errors point the same way.

**First step, and it is not a code change.** Regress `prompt_ms ≈ f + prompt_n / r` per
backend from logs we already have (the JSONL `done` record carries `prompt_n`/`prompt_ms`/
`cache_n` — `src/status/src/view.cpp:182-183`), fitting cold turns (`cache_n ≈ 0`) and warm
turns separately, and print which case the fleet is in: real floor, or a prompt-length mix
artifact. That answer picks the fix (two-parameter estimator vs a `prompt_n` gate like the
decode bins' `min_stream_tokens`), and no fix may be proposed before it exists.

**The testkit half is closed; the fit is still the first step.** `mockllama` could not express
the defect — `timing_object()` computed `prompt_ms` with no floor term at all — so
`--prefill-floor MS` and `--prefill-floor-after N=MS` now exist: the floor term is
`tools/mockllama/main.cpp:580-594` (added to the REPORTED `prompt_ms`, and only where
`prompt_n > 0`, under both key names), parsed at `:1516-1546`, documented in the file header and
`usage()` against `--prefill-ms` (slot-occupancy simulation for `--slots-shape`, not a timing).
Default 0 is bit-identical, so no pre-#41 golden moved. `tests/integration/test_prefill_floor_flag.cpp`
pins the plumbing: one spec, one flag apart, and the same request shape differs by exactly the
floor and by nothing else (`prompt_n`/`cache_n`/`predicted_ms`/`predicted_per_second` identical
across the two boxes; manual smoke on the same binaries at speed 100 read `prompt_n` 52 ⇒ 520.0 ms
unfloored against 850.0 ms at `--prefill-floor 330`, with a streamed request taking 0.055260 s
against 0.055258 s — the floor is not on the wire). A full cache hit still reports 0, and the JSONL
`done` record carries the inflated value verbatim. **What that leaves un-fixed, for the docs half
of the workplan's §7:** the testkit's own flag list, `docs/spec/llmp/modules/app-integration.md:112-124`
— the surface `--speed-after` and `--load-curve` are documented on — names neither new flag, and
workplan §7 lists `llmp-spec` §9 but never that file. First step is one entry per flag in that
list's shape, carrying the same `--prefill-ms` disambiguation the mock's `usage()` now does.

**Decisions.** Gated to `--tune=measured` or applied at `load|cache` too (the lower tiers
are byte-frozen below `Config::measured`, `src/perf/include/llmp/perf/perf.hpp:50-54`), and
a routing-behavior change is not a patch: this is `v0.6` work, not `v0.5.x`.

**Workplan.** `docs/workplan-41-prefill-floor.md` is this entry written out seam by seam — the
estimator design against the existing `Curve` precedent, the three options and why the gated
two-parameter one is recommended *if* step 0 says the floor is real, the `PlacementOracle` read
defaulted so the frozen tiers cannot move, persistence, the `mockllama --prefill-floor` testkit
gap, the test matrix, the docs to change (including deleting `perf.md` §3's "Not fixed"
paragraph), the gates and the `v0.6.0` ritual. It opens with the step-0 evidence that is already on
disk. Step 0 still came first: the plan branches on its answer, and a fix proposed without it is
what the entry's `unmeasured` status existed to prevent — the measurement has now run, and the
verdict is below.

**Measured 2026-12-16 — step 0 closed, verdict floor real.** `scripts/prefill-fit.py` now fits
`prompt_ms ≈ f + prompt_n / r` per backend, OLS **with intercept**, from the `done` records the
fleet already wrote (`src/status/src/view.cpp:182-183`); it sends no request anywhere, ever. The
pinned reader is `python3 scripts/prefill-fit.py --self-test`: it recovers a known `f`/`r` from a
synthetic mix within tolerance and demands the honest non-answers — `n=2` unfittable, zero
`prompt_n`-variance level-only, full hits recovering the floor, negative intercepts reported
negative, torn lines and `cache_n=−1` counted and skipped. The fits over
`audit-20261213{a,b,c}.jsonl` and `20261216b.jsonl` (per-log table in
`docs/workplan-41-prefill-floor.md` §2):

| box | cold `f` → `r` | warm `f` → `r` | joint `r` | ratio estimator today (all / `prompt_n>500`) |
|---|---|---|---|---|
| jaguar (1213 logs) | 345–856 ms → 4,995–5,082 tok/s (n 19–402, R²≥0.997) | 436–776 ms → 4,170–4,507 (n 164–338) | 4,855–5,082 | 269–877 / 944–1,538 |
| taddi-mason-1/2/3 (1213) | 252–770 ms → 946–1,269 (n 5–55); one n=5 fit came back **−2,467**, reported negative, flagged | 531–1,145 ms; n≥100 fits → 1,228–1,298 | 587–1,294, mix-dependent | 105–254 / 438–935 |
| 20261216b (post-restart) | jaguar n=3 thin only | jaguar 684 ms → 4,222 (n=129); taddi 696–883 → 895–1,158 (n 20–39) | jaguar 4,608; taddi 1,158–1,204 | 104–553 / 627–1,488 |

Twenty-five of the twenty-six fittable cold/warm populations carry intercepts of 252–1,145 ms
(the 26th is the flagged negative) — the mix-artifact case this entry could have died on
(cold `f ≈ 0`, joint `f ≈ 0.3` only) is not what the fleet shows. Three findings ride along,
each changing a sentence above it: the TRUE rates (jaguar ~5,000, taddi ~1,200) exceed even the
ratio estimator's **`prompt_n>500` medians** — the floor contaminates those too, so option B's
gate buys part of the overcharge back and never the rate; the three taddi siblings agree within
~10% where the fits are solid (warm 1,228–1,298 on 1213c, five percent apart) and ~15% where
they are thin, which is class pooling (`class=taddi`, #39) validating itself on the floor
dimension too; and the "~0.33 s floor" cited above understates taddi — jaguar's floor is
0.35–0.86 s, taddi's is a measured 0.53–1.15 s, so one operator-set constant (option C) is
wrong box-to-box and only option A learns it. One caveat travels with the numbers and goes in
the decision text: the model carries **no k term**, and prefill slows under concurrency — the
post-restart jaguar warm fit opened at 356 ms / 1,961 tok/s over its first 22 samples and read
684 ms / 4,222 once long warm turns gave it leverage. Accepted limitation of a two-parameter
estimate, recorded so the next session does not re-derive it from a residual plot.

**Shipped on the v0.6 branch 2026-12-17 — the wire is closed and the flip is pinned.** The
estimator (`PerfModel::prefill_floor`, gated 2×/4× off `min_samples`), the core seam
(`t_pre = uncached/pt + prefill_floor_s`, `MeasuredPolicy::arithmetic_covers` demanding both
halves), the mock flags, and now the app adapter (`PerfPlacementOracle` forwards the read,
`src/app/main.cpp:264-266` — one line, no gate of its own) are merged end to end; `--tune-min-samples`
drives the ladder because `main.cpp:752` feeds `pcfg.min_samples` and the ctor derives 2×/4×
(`perf.cpp:86-92`). `tests/integration/test_prefill_floor_flip.cpp` proves the behavior
change: equal-spec boxes `aaa`(--prefill-floor 330)/`zzz`, gates crossed at `--tune-min-samples 3`,
four fresh-session probes ALL leaving the floored box against an LRU+name tie direction that
favors it — and the flag-off leg resolving the identical probe sequence to `[aaa,zzz,aaa,zzz]`
with start-record `ratio == 1.0` exactly. Full `-L integration` ran 22/22: **no pre-existing
golden shifted**, and the mechanism is now known, not hoped — measured-tier suites keep the
floor unknown (second-scale fleets do not cross the default 4×20=80 gate), and warm-session
traffic is admitted by KEEP, which is priced but never scored (§7.2 affinity outranks
scoring), so the covers tightening cannot reach it. Two things this lane found and did NOT fix:

* **The covers-with-floor tightening has no spill-door e2e expression on two boxes.** The
  scored paths where `arithmetic_covers` reads the floor are the spill door
  (`bound_overflow`, `src/core/src/router.cpp:514-535`) and the migration seam's internal
  scores; a spill candidate priced with the waiver must hold fitted-rate AND known floor while
  its flag-off twin lacks ONLY the floor — but both boxes learn the same intercept ≈ 0
  (fitted, known) or ≈ −ulp (denied) state from identical traffic, so no 2-box boot separates
  the legs. A 3-box topology (or a stamped-`price` ratio across boots, ×4 exactly) is the
  shape that can. Until then §7.1-retention-with-unknown-floor is pinned only at unit tier
  (`tests/core/test_measured_policy.cpp`), first step: one spill-door case whose candidate is
  warm-held by a third session so the factor is observable.
* **The mock's LCP includes the chat role wrapper, so same-length fresh prompts are NOT
  zero-variance.** `prompt_text()` concatenates `role + '\n' + content`
  (`tools/mockllama/main.cpp:370-385`), and the slot LCP of a fresh-first-char prompt covers
  exactly that header: a 512-char content reports `prompt_n` 518 on a box's FIRST turn and
  513 on every later same-length turn (measured). A fit engages on that ±5-token spread — the
  flag-off leg of the flip suite was born flaky for exactly this reason before it switched to
  re-asked prompts (`prompt_n = 0`, unfeeding the fit on evidence count). Not a bug (real
  boxes charge template tokens too), but any future zero-variance fixture must re-ask or
  account for the +6/+5, and a docs sentence in the mock's header is the fix's whole cost.

### The `prefill-fit` reader can print `-Infinity` in `--json` from a hostile-but-finite log · `open`

**Exists today.** `scripts/prefill-fit.py`'s `ols_fit` (`scripts/prefill-fit.py:115`) treats
every degenerate path as an answer, not a crash: the loader's `num()` (:110-112) refuses
non-finite *inputs*, the squares multiply (:136-141, `** 2` raises OverflowError where `*`
returns inf), and an `sxx` that overflows lands in the honest level-only branch (:144-152).
`--self-test` and the attack battery — `tests/attacks/prefill_fit_attacks.py`, now the ctest
`prefill_fit_attacks` — are green across that space, and the ordinary path's `--json` is
verified strict-JSON-clean by the battery's rejecting parser.

**Gap (QA residual — recorded, not rewritten).** The gates stand on the *sums*, so a derived
value still slips: measured on the current script, a log of five records with
`prompt_n ∈ {1e-160…5e-160}` against `prompt_ms ∈ {1e160…5e160}` — every value finite, every
value passes `num()` — keeps `sxx` finite (denormal, > 0, the :144 gate passes), and then
`slope = sxy / sxx` (:153) returns `inf` and `f = ybar − slope·xbar` (:154) is `−inf`:
`--json` (:509) prints `"f_ms": -Infinity` — **not strict JSON** (RFC 8259 has no such
token; a strict parser rejects the document; `r2` leaks as `NaN` too) — while the human
table renders `-inf` honestly, exit stays 0, and `--self-test` stays green. No C++ reader
consumes this output anywhere in the tree, which is exactly why it survived: the battery's
strict-JSON check rides the ordinary path, and its crash-regression cases are the 1e154
class where `sxx` itself goes inf and :144 answers level-only. Recorded 2026-12-17 by the
flip-suite QA lane and deliberately NOT folded into the #41 entry, whose release-commit
pruning would otherwise take this residual down with it.

**First step.** Decide the semantics, do not sand them: an infinite DERIVED value is the
same honest answer as an infinite sum — "this population does not support a line" — so gate
`slope`/`f` on `isfinite` exactly as :144 gates the sums (level-only verdict, `r_tok_s`
stays None), then extend `prefill_fit_attacks.py`'s strict-JSON assertion to cover the
finite-huge path. The `-inf` in the human table may well be right; changing what the value
means is the semantics call this note exists to defer on purpose.

### Pool same-spec machines into one model class · `partial`

**Ask.** All `taddi-mason-*` machines are the same spec; treat them as one class so the
evidence from three boxes fits one model instead of three thin ones.

**Exists today — more of this is built than the ask assumes.** Two mechanisms ship:

* **Explicit** `class=S` on a `--backend`: "backends with the same class share the fitted
  concurrency curve, and a class sibling's trusted level centers a newcomer's prior"
  (`src/util/src/argparse.cpp:41-43`, parsed at `:300-305`). Pooling is always SHAPE
  (`src/perf/src/perf.cpp:446-485`, the level-normalized hot bins of every member), and an
  explicit class **additionally** centers the newcomer's level prior (`perf.cpp:534-545`,
  `pool_level` at `perf.hpp:117-121`).
* **Automatic** classing already runs: the ticker derives
  `fp:build_info|model_alias|n_ctx|total_slots` from the backend's own `/props` and files
  untagged backends under it, shape-only, never overwriting an explicit `class=`
  (`src/app/main.cpp:1168-1183`). Decision #39 states the split: an explicit class pools shape
  *and* level, a fingerprint match pools shape only (`docs/spec/llmp/llmp-spec.md:855-857`).

**Gap.** `fp:` keys on build + model + capacity, **not silicon** — `hardware` is dropped at
the parse boundary by doctrine (`src/llamacpp/include/llmp/llamacpp/metrics.hpp:24-27`), so no
GPU/vendor fact survives anywhere and two different GPUs running the same build with the same
alias and `n_ctx` collide into one class and pool curve shapes across genuinely different
physics. Conversely one box serving two backends shares a fingerprint (shape-pooling is
coincidentally right there — levels stay separate — but shared-core contention is invisible to
the fit).

**First step, and it is an operator action with zero code.** On a homogeneous fleet, say the
class out loud: `--backend url,slots=…,class=taddi-mason` on each box. That switches on the
level-prior pooling a fingerprint deliberately withholds, so a new or restarted box starts at
its siblings' level instead of the `speed=` hint. The code question left over is a decision,
not a defect.

**Decisions.** (1) Is the fingerprint good enough to document as "same build + model +
capacity, **not** same box" (`main.cpp:1168-1182` comment + `llmp-spec.md:1168`)? (2) Or is it
worth re-admitting one vendor `hardware` string across a boundary that intentionally dropped it
— a field in `BeMetrics`, one parse branch at `src/llamacpp/src/adapter.cpp:605`, its digest
appended to the `fp:` key at `main.cpp:1179-1181` — to separate twins that differ only in
silicon? If (2): pin the parse in `tests/llamacpp/` and make a mockllama pair differing only in
`hardware` land in different classes while identical fingerprints share one shape.

### Store the performance model between runs · `shipped, in use on the live fleet; default off`

**Ask.** Do not relearn the fleet on every restart.

**Exists today — this is built, and it round-trips.** `--state-file` (M6b) writes atomically on
`--state-save-interval` plus once in the shutdown drain, loads once at startup, rebases ages by
the wall-clock gap since `saved_ts`, drops unknown names and URL-swapped rows
(`src/app/main.cpp:325-352`), discounts each entry's samples by `0.5^(age/half_life)` and
applies `--stat-ttl` (`perf.cpp:857,877`). For the **measured** submodel specifically the
posterior's mean **and** variance are de-projected and restored
(`mu = log(level_tps)`, `s2 = sigma_log² − kProcessQ·age`, `perf.cpp:904-919`) together with the
trust gate's `has_mu/s2/last_obs/trusted_once` Schmitt latch — pinned at
`tests/perf/test_measured.cpp:484-510`. `--persist-bindings` puts the affinity table in the same
document.

**Gap (narrow, and mostly deliberate).** Off by default: an empty `state_file` disables load
*and* save entirely (`src/util/include/llmp/util/options.hpp:80-83`). Deliberately not restored:
the decision #40 audit counters (written, never read back — "the durable record is the JSONL
stream", `llmp-spec.md:881-884`) and the probe cadence (`probe_last` is ticker-local,
`main.cpp:1109`, so the first idle tick may probe immediately). And the fit is never restored
*as a fit*: it is re-derived at read time from the restored hot bins (`perf.cpp:446-511`), so
the age discount can quietly drop a class's bins below `min_samples` and the curve reverts to
the 1/k prior with only a `fit` edge event to mark that it happened.

**First step.** Decide whether this fleet should run with `--state-file` at all — for the ask as
phrased there is no code to write. Then verify what a restart actually keeps, which today is
covered only at `--tune=observe`: `tests/integration/test_state_file.cpp` should gain a
`--tune=measured` case that restarts a mockllama fleet and asserts `measured.level_tps/n_eff/
trusted` survive a <300 s gap, and that a >300 s gap reads `trusted:false` alongside an immediate
probe record.

**Decisions.** Whether a state file older than the 300 s trust age should ever restore trust —
relaxing that at load means placing traffic on a belief the gate exists to refuse. And whether
"the discount can break a class fit" earns a sentence in `modules/perf.md` §5 (it deserves one
either way).

**Measured on the live fleet, 2026-12-16 (`~/.llmp/logs/20261216b.jsonl`) — the experiment above
ran itself.** Kill at 08:58, relaunch at 09:04, so the doc was 312 s old at load, i.e. 12 s past
`kTrustAgeS = 300`: `state: loaded 4 backend(s), 0 discarded (312 s old) → seeded` and
`bindings restored 1, dropped 0` — so the *evidence* survives (it is governed by `--stat-ttl`,
7 d) while *trust* does not, and all four boxes took one boot probe (`main.cpp:1200-1205`,
deliberate: "a warm start is worth one controlled decode") and re-crossed the gate 4 s later. The
seed is measurably not nothing: the first trust edge came at **`n_eff` 8.2-8.6**, against **5.24**
on the cold-booted run the same morning. Two things for the test above, then: the practical window
is "restart inside ~4 min of the last save" (`--state-save-interval 15` widens it), and the cost of
missing it is four synthetic decodes, not a cold fleet — which is a real argument for keeping the
gate strict.

**The open question the restart raised, and it is the expensive one.** The first request of the
restored session logged `bind reason:"load"` — **a fresh binding** (`src/core/src/affinity.cpp:95`),
not the `"prefix"` refresh (`:81`) that every later request in the same run logged and that 471 of
515 requests logged before the restart. `index()` looks the session up by id and the id printed
identical, and the row was reported restored-not-dropped, so either the restored row was not
visible to the first admit's `index()`/`resolve()`, or the `full`+`chain` pair in the document does
not reproduce a checkpoint match for a conversation that grew while the proxy was down
(`main.cpp:476-521` synthesizes a `PromptDigest` and rides the normal path; §6.3 replaces the chain
on a re-index). Today it cost nothing — the scored placement agreed with the restored row (jaguar)
and the first `done` reused 128 122 tokens, so the KV was where it should be — and that is exactly
why it would stay invisible: **the case that hurts is the one where scoring picks a different box
than the restored row, and on this fleet that is ~128 k tokens re-evaluated, ≈110 s at the
measured 1162 tok/s.**

**Correction to what I wrote here first, because the repo's own rule applies to me too.** I claimed
`--persist-bindings` had no integration coverage. It has a dedicated file,
`tests/integration/test_persist_bindings.cpp`, and its case A is close to the assertion I said was
missing: boot 1 places prompt P on the better-hint box, boot 2 **flips the hints** so cold placement
would move P, and the reloaded binding direct-admits the original box — "binding beats placement ⇒
reload is live", with the hash-only document shape pinned too; case B is expiry-drops-at-load, case
C is flag-off-ignores-the-array, plus `persist_bindings_corrupt_rows_are_dropped_not_fatal`
(`:111`, `bindings restored 3, dropped 8`). So the reload is proven live. What case A replays is a
**byte-identical prompt**, which is the easy digest: the stored chain is a prefix of itself. The gap
this restart points at is the narrower one — **a conversation that grew during the outage**, whose
incoming chain has checkpoints past the stored `full`, where §6.2's deepest→shallowest walk should
still land on the stored deepest checkpoint at depth n−1. The test worth writing is case A with one
extra turn appended between the two boots, asserting the second admit is a direct-admit to the
stored backend (`reason:"prefix"` at worst, `keep:true` in the stamp) and NOT a scored placement
that happens to agree — "happens to agree" is precisely the outcome that makes a 110-second
mis-placement look like a pass in a two-box test, so the fixture must flip the hints while the
conversation grows, or it proves nothing that case A did not already.

### Back the probes off as the model firms up · `partial`

**Ask.** A probe is a real decode on a real box; a box that is well known should be asked less
often than one nobody has measured.

**Exists today — half the ask already works.** The probe runs only on the maintenance ticker
(T3), only at `--tune=measured` (`src/app/main.cpp:1159-1206`), never while the box is unhealthy
or busy (`:1188`), over a dedicated non-pooled connection with the whole transaction capped by
`--probe-timeout` (`src/http/src/client.cpp:649-655`), with a route ladder
`/completion`→`/v1/completions`→`/v1/chat/completions` latched per backend and a one-way
`probe_unsupported` latch on all-404 (`src/llamacpp/src/adapter.cpp:153-157, 719-726`). **A
trusted posterior is never probed at all** (`main.cpp:1189`, gate
`src/perf/src/perf.cpp:582-592`) — that is a back-off, and it is the one that matters most.
Its result is ingested honestly as a k=1 sample with `src=2` and its own audit counter, and
discarded if the concurrency pair was not 0/0.

**Gap — and the binding constraint is not the one the flag names.** Measured on the live fleet
when it was restarted on 2026-12-16 (`~/.llmp/logs/20261216a.jsonl`, `--probe-interval 60`): a
box's boot probe at 13:37:52 took it to `trusted` at `n_eff 5.24`, and with **no traffic at all**
it was re-probed at 13:42:08 — **256 s later**. That is not the interval, it is the trust gate
un-latching: `kTrustAgeS = 300` demotes a silent box outright (`src/perf/src/perf.cpp:57-59`) and
σ-regrowth demotes it sooner when its evidence is thin, since
`n_eff(t) = n₀ / (1 + n₀·t/1800)` (`kProcessQ = (ln 2)²/1800`, `perf.cpp:47`) crosses the
Schmitt floor `kTrustLo = 3` at `t = 1800(n₀−3)/(3n₀)` — **256 s at the boot value `n₀ = 5.24`, to
the second.** That σ arm's asymptote is 600 s as `n₀ → ∞`, but on the second boot, with the boxes
seeded to `n₀` 8.2-8.6 (σ arm ≈ 390 s), the observed steady-state gap was **301-302 s on every
box**: `kTrustAgeS = 300` fires first, and the 600 s asymptote is unreachable while the age cap
stands. Either way an idle box is re-asked every ≤300 s whatever `--probe-interval` says, and
`--probe-interval` only sets the floor once demoted and the re-ask rate of a box whose probes keep
failing (only a 404 latches silence). The previous day's 1855 probes over 41 h — one per box per
~320 s — *is* that ceiling, not the `10 s` the fleet was launched with. Two consequences for this
entry: the ask "a well-known box should be measured less often" is **capped at 5 minutes of
silence today, no matter how well known it is**, and the cost is not the emergency I first
reported — a probe is ~1.0-1.2 s (`ms` median 1125 today; 519 jaguar / 1060 taddi on 2026-12-13),
so one per 300 s is **~0.35% of a box's wall clock**; the "8-12%" figure is a share of *busy*
decode-seconds on a fleet that was idle for most of those 41 h, which is the wrong denominator and
I should not have led with it. What is still genuinely missing is the **fleet-wide budget** (the
thing that bites at 40 boxes, not 4: N idle untrusted boxes cost N serialized decodes inside one
T3 tick, delaying `affinity.sweep`, the `EvictSink` drain and the state save) and the fact that
the σ and `n_eff` needed to do better are **read at `main.cpp:1187` and thrown away**.

**Smallest honest change.** Extract the gate into a testable seam —
`perf::PerfModel::probe_due(backend, now) → {due, why}` — called from the ticker block at
`main.cpp:1184-1206`, fed the σ/`n_eff`/age it already reads, plus a per-tick token bucket. The
back-off has to move the **demote boundary**, not the cadence, or it changes nothing: let the age
cap scale with evidence (`max(kTrustAgeS, t_demote(n₀))`, bounded by a `--probe-max-age`) so a
heavily-observed box can go 10 silent minutes instead of 5. Moving only the σ path changes nothing
for a box that is well known — that is exactly what the 301-302 s measurement says. A
`--probe-interval-max` alone is inert for the same reason — write that down before anyone spends a
session adding it.
`--probe-budget SEC` (fleet decode-seconds per interval) remains the knob worth having.

**Test to write.** `tests/perf/test_measured.cpp` fake clock: one fused observation ⇒ no probe
for ≥ interval, and σ regrowth to the demote boundary re-arms it **exactly once**; a budget test
where 8 idle untrusted backends and a `--probe-budget` yield ≤ `ceil(budget/probe_ms)` asks per
interval, asserted through the `probing.requests` ledger
(`tests/integration/test_tune_measured.cpp:553-620` already asserts that ledger and its
inertness one tier down).

**Decision.** Is a probe allowed to hold up llmp's own maintenance (T3 head-of-line blocking of
up to N × `--probe-timeout`), or must probes move off T3 / become cancellable when real traffic
arrives?

## Routing

### Failover: a dead box still owns its queue, and a mid-stream death marks nobody · `partial`

**Ask.** A backend dies ⇒ its requests go elsewhere, promptly, without the operator watching
429s pile up.

**Exists today — the pre-head path is complete and correct.** A connect failure before the
response head releases the lease, marks the backend unhealthy **immediately** (no waiting for the
poller) and re-acquires with that backend excluded; the exclusion is honored in the candidate
filter, at every wake, and for affinity (`src/proxy/src/pipeline.cpp:863-877`,
`src/core/src/policy.cpp:47-49`, `src/core/src/router.cpp:309,328,431-435`). Bindings on a down
box are evicted with reason `BackendDown` and its `warm_holder` is cleared
(`router.cpp:677-681` → `src/core/src/affinity.cpp:201-213`). All-down answers 503
`llmp_no_backends` at enqueue and releases waiters with `NoHealthyBackend` after one
`--health-interval` of grace (`router.cpp:282-297,423-424`).

**Gap — three specific things, not a general "failover is missing".**

1. **A mid-stream death marks no one.** `Action::MidFail` (`pipeline.cpp:851-862`) closes the
   client stream and records `upstream_failed`, but never calls `on_health(false)`, so the box
   stays `Healthy` in the document until the next poll (≤ `--health-interval` 15 s) and keeps
   winning admission in the meantime. Mid-stream *retry* is deliberately out (buffer-and-resume
   is a §12 hook); the one-line health report on that path is not out, and is the cheap half.
2. **Waiters bound to a dead backend burn the whole `--queue-timeout`.** `on_health` does wake
   the kernel, but the bound-admission loop breaks on `!healthy()` (`router.cpp:308`), so under
   the default `--bound-full-policy=wait` they sit out the full 120 s and expire as 429 on a box
   llmp has already declared dead. Only `spill` rescues them (`router.cpp:257-273`).
   `tests/core/test_router_failover.cpp` currently *pins* that behavior
   (`bound_ticket_on_unhealthy_backend_times_out_not_spilled`) — a fix changes that test's shape,
   deliberately and visibly, not silently.
3. **`--retries` defaults to 2 attempts total**, so a fleet of three or more never tries
   candidate #3 during an outage (`options.hpp:57`).

**Smallest honest change.** Generalize the bound-waiter re-decide so it also fires for `Wait`
when the bound backend is `Unhealthy` — keep the ticket number, rejoin the global FIFO, say so in
the log (`router.cpp:257-273`); add one `on_health(bid, false, …)` to the `MidFail` branch; and
let `--retries` mean "every candidate" at a sentinel value. No new knob is strictly required; if
the rescue needs an opt-out it is `--wait-on-down wait|spill`, in the existing policy-naming
style.

**Tests.** Fake clock, `tests/core/test_router_failover.cpp`: a bound waiter resolves to a
**survivor's** lease at `on_health(t1, false)`, and still times out at `--queue-timeout` when
there is no survivor. Integration, `tests/failure_topology` (mid-run `SIGKILL`): the killed
backend's `/stats` row reads `Unhealthy` **without** waiting a poll cycle, and `--retries 3`
across three mockllamas turns a 502 into a 200.

**Decisions.** May a waiter be re-pointed off the backend its affinity binds it to — paying a
full re-prefill and contradicting §6.3's "the binding follows service" — the instant that box is
known down, and must that be reversible when it rejoins?

### Move load onto a box that came back · `open`

**Ask.** A backend returns ⇒ the fleet actually uses it, instead of letting it idle while
`--persist-bindings` keeps everyone pinned where they were.

**Exists today.** Recovery is a successful `GET /health` on the slow `--offline-probe-interval`
(60 s) cadence (`src/llamacpp/src/health_poller.cpp:84-107`) → `Router::on_health(ok=true)`:
cold rejoin, `warm_holder` and `down_since` cleared, then one admission pass that re-scores the
global FIFO (`router.cpp:322-344`) — so **already-queued unbound waiters do land on it
immediately**. It carries no warm penalty (its holder is empty) and its `active+1` denominator is
1, which is exactly why a *fresh* conversation prefers a rejoiner over a warm-penalized survivor —
pinned by `tests/integration/test_backend_offline_cycle.cpp`, which also pins that the
pre-kill conversation does **not** land on it. The migration veto can move a bound session
*onto* a newcomer too, because `migration_target` takes the global argmax rather than an escape
hatch (`policy.cpp:271-279`) — but it needs 1.25× sustained 45 s, and a hint-priced box cannot
outbid a hot-measured incumbent.

**Gap.** There is **no rebalancer of any kind** — no placement pass on the ticker, no exploration
bid for a candidate with no belief — so a restored box gets only whatever new unbound traffic
happens to arrive, for exactly as long as its `speed=` hint understates it. Three structural
holes:

1. **The anti-exile boost is gated on having a belief.** `MeasuredPolicy::score` multiplies by
   `exp(0.5·σ_log)` only when a *trusted* posterior supplied the rate
   (`policy.cpp:217-226`); a box with no posterior falls to `speed/k_after` with no multiplier at
   all (`policy.cpp:202-211`) — the one state that most needs the bid gets none of it.
2. **Nothing re-validates a rejoining box's model.** `PerfModel::states_` is keyed by name and
   nothing clears it on down/rejoin (no reset exists in `perf.cpp`/`perf.hpp`), so a box down
   < 300 s rejoins **still trusted on its pre-restart belief** — possibly a different build or
   `-np` — and its idle probe stays suppressed by that belief.
3. **The rejoin itself triggers no probe.** The surviving `probe_last[name]` (`main.cpp:1200`)
   keeps the ticker from asking the newcomer what it can actually do.

**Smallest honest change.** Give a candidate with no trusted posterior the prior's own σ
(`σ_log = ln 2` ⇒ ×√2, the constant already documented at `policy.cpp:183-188`) so an unmeasured
box bids, samples, and earns the real multiplier; and on a `Healthy` rejoin mark its perf entry
untrusted-and-due (`perf::PerfModel::invalidate(backend, now)`) and clear `probe_last[name]` so
the ticker asks it on the next tick. Knob, house style: `--coldstart-bonus F` (default √2, 1
disables).

**Tests.** `tests/core/test_measured_policy.cpp`: an oracle that answers for one box and not the
other must still let the unmeasured box win while idle — and note this **narrows the file's
existing "ALL-COLD is bit-identical" property**, which must be re-scoped on purpose, with the
reason in the test's own comment, not quietly worked around.
`tests/integration/test_backend_offline_cycle.cpp`: restart on the same port ⇒ `X-LLMP-Backend`
shifts **existing** conversations onto the rejoiner, and `probing.requests` rises within one
`--probe-interval`.

**Decisions.** May an already-bound conversation be interrupted and moved onto a recovered box (a
paid full re-prefill against §6.3)? And may a rejoining box's retained posterior be thrown away —
or is "I already measured that box this morning" exactly what the operator wants kept?

### Two requests land on one box while its idle siblings wait · `answered, fence to write`

**Ask.** The operator's report: "2 requests get routed to taddi-mason-1 while
taddi-mason-2 and -3 are idle. There is no way that is a better load balance than
distributing." Either it is intended and the page should say so, or it is a bug and it needs
a test.

**Verdict from the code (no fleet access needed to reach it).** Three answers cover the
observation, and only the third is a defect candidate:

1. **Same session, never scored.** A digest hit whose target is healthy and has a free slot is
   direct-admitted with **zero** `best_locked` calls (`src/core/src/router.cpp:442-443,
   508-511`) — §6.3, intended. And §6.2/§6.4 make it wider than it looks: identity is derived
   from the digest (`src/core/src/digest.cpp:86-102`), the pipeline **adopts the hit's session
   id** and ignores `X-LLMP-Session` (`src/proxy/src/pipeline.cpp:545-552`), and a shallower
   conversation sharing a checkpoint adopts the deeper owner's session
   (`src/core/src/affinity.cpp:104-124`). Two agents running one harness with one system prompt
   are one session, so they stack by design.
   *Fingerprint:* `live` is keyed by session (`src/status/src/model.cpp:109,300-305`), so
   same-session concurrency renders as **one `live[]` row while `backends[].active == 2`**.
2. **Warm reservation, the arithmetic that stacks.** An idle sibling inside `--cache-reserve`
   (600 s) is multiplied by `warm_penalty` 0.25 (`src/core/src/policy.cpp:58-71`), and
   `warm_since` is **refreshed at every release** (`router.cpp:578-579`). So a busy box-1 scores
   `1/(1+1) = 0.5` and an idle-but-just-released sibling scores `1/1 × 0.25 = 0.25` — the new
   session stacks. With equal `speed=` a *clean* idle box wins 1.0 > 0.5, so the static tier
   never stacks on arithmetic alone: **the only stacking path is a still-discounted idle box.**
   Related and worth knowing: ties break fewer-active then **lexicographic name**
   (`router.cpp:161-163`), so a cold fleet always opens on `taddi-mason-1`.
3. **Refuted, so nobody spends a session on it.** Synthetic probes hold no lease — they run only
   when `active == 0` and never enter the router (`src/app/main.cpp:1188,1218`), so they cannot
   make a box look busy; `cfg.slots` appears only in the candidate filter and the bound-queue
   divisor, so a big `slots=` *permits* stacking and never *prefers* it; and the migration veto
   only moves a session **off** a box (`policy.cpp:262-302`), it cannot stack (though two
   sessions may each migrate *onto* a posterior-fast box).

**Measured on the operator's own logs before anything else — and it changes the mix.** The
2026-12-13 run (`audit-20261213c.jsonl`, 515 requests over 41 h) says the load-balancing tier
barely gets a vote, so item 3's refuted mechanisms were never in play and item 1 is the fleet's
actual shape:
**bind reason `prefix` 471 vs `load` 45**, and **469 of 515 admits carried `keep:true`** — 91% of
admissions rode an existing binding and were never scored. Scanning all 515 for the reported shape,
two *distinct* sessions overlapping ≥2 s on one taddi box while another taddi box had nothing in
flight, yields **exactly one event, and that admit was also `keep:true`** — affinity, not the warm
discount: **hypothesis 2 has never actually fired on this fleet**, so its FAIL-able assertion below
is a fence to write, not a bug to fix. Stacking on **jaguar** was common (73 such overlaps) and is
correct arithmetic: jaguar measures 81 tok/s solo, 45.6 at k=2 and **40.6 at k=3**, against an idle
taddi's 35, so a busy jaguar genuinely beats an idle sibling and "distribute anyway" would make the
fleet slower. Two facts to carry into any real fix: the k=2/k=3 bins come **only** from real traffic,
because probes run only when `active == 0` and can therefore never fill k>1 — and there is **no
measurement of jaguar past k=3** while `slots=16` lets llmp put up to 16 streams there, so everything
the tier believes about jaguar at high k is the fitted curve extrapolating.

**Operator recipe — settle it in one request while it is happening** (`/stats` takes the API key
or the dashboard token):

1. `curl -s -H "Authorization: Bearer $KEY" localhost:4000/stats | jq '[.live[]|{session,
   backend,req_bytes}],[.backends[]|{name,active,slots,healthy,warm_holder,queued}]'` — the same
   `live[].session` on both = mechanism 1; distinct ids = not binding.
2. `.bindings_view[]|{session,backend,depth}` — one session → box-1 at small `depth` for two
   different workloads = the §6.2 prefix-merge; two bindings that both chose box-1 = go on.
3. `curl -s 'localhost:4000/stats?since=0' | jq '[.events[]|select(.ev=="start")][-4:]'` —
   `tune.keep:true` is a direct admit, `tune.div_hint:true` means the measured tier diverged from
   the static hint, and **no `tune` object at all means the tier is off**, which kills the
   "it believes box-1 is faster" theory in one look (`.meta.tune` confirms).
4. Siblings' `healthy`/`last_error`/`down_since` — `Unknown` and `Unhealthy` are never candidates
   (`policy.cpp:45`), and recovery waits a `--offline-probe-interval` (60 s).
5. Warm-reservation check: `.backends[]|{name,warm_holder,active}` beside `.recent[:6]` — box-2/-3
   idle with `warm_holder` set by a `done` under 600 s ago, while box-1 carries a stream older
   than that = mechanism 2, the defect-shaped one.
6. Control experiment, definitive and client-side: send two bodies whose **system prompts
   differ**. Byte-identical prefixes always land together (intended); if differing prefixes
   spread, it was identity all along.

**The test that decides it.** `tests/core/test_router_prefix_merge.cpp`, fake-clock jaguar/taddy
harness (`tests/core/core_test.hpp`, the `test_router_motivating` pattern):
*Pass-if-intended* — bind session A to taddy-1, acquire the same digest again while the lease is
held, assert both leases on taddy-1 with `taddy-2.active == 0` (no candidate was ever scored).
*FAIL-able, the real question* — taddy-1 holds one lease **older** than `cache_reserve` (its own
window dead) and taddy-2 is idle but released someone 1 s ago (window open); a third session
acquires. Today it lands on **busy taddy-1** (0.5 > 0.25). If the answer is "a box with no
traffic should not still be discounted", the fix is to drop or bound the discount once
`active == 0`, and that assertion flips — which is a placement change, so it is `v0.6`-line work
with the same semver care as #41. Mirror at integration level on a 3-mockllama topology using the
`test_opencode_shape.cpp` real-harness fixtures, asserting distinct-vs-shared `X-LLMP-Backend`
per hypothesis.

## Dashboard

### Draw the learned model per backend · `open`

**Ask.** Show, per server, the performance model llmp actually believes — the operator's
image is a simple line plot.

**Exists today.** Every number a plot needs is already on the wire, so **no `/stats` field is
required** (and `schema` stays 1 either way). The `perf` section is merged by the proxy after
`render_stats`, **full documents only** (`src/proxy/src/ui.cpp:266-268`) and is retained
across ticks (`src/ui/app.js:1155-1167`) — the 1 s tick frame deliberately carries none of it
("everything that moves between two ticks", `src/status/src/view.cpp:674-676`). Per backend
(`src/perf/src/perf.cpp:643-733`): `tps_by_k[]{k,samples,tps,hot,avg_out?}` (only bins that
were lived; bin = round-half-up mean of `k_admit`/`k_end`),
`measured{level_tps,sigma_log,n_eff,trusted,band_lo_tps,band_hi_tps,confidence,
curve{alpha1,alpha2,fitted}}`, and `audit{samples,rejected,lengths_used[],lengths_rejected[]}`.
The model's shape is `r(k) = k^-α1` to the knot, `knot^-α1·(k/knot)^-α2` beyond, fitted by
least squares on level-normalized hot bins pooled across the class, α clamped [0,2], and
**no fit anywhere ⇒ `r(k) = 1/k`, the §7.1 cold prior itself** (`perf.cpp:446-517`).
The page also already knows how to earn a card line: the tuner line's `.tbin` bars
(`app.js:776-807`, `app.css:156-168`) and the fleet's two remaining canvases
(`app.js:1080-1147`).

**Gap — what to draw, and what must not be.** Plot **rate against concurrency**, not rate
against time: x = k (1..`max_bins`), y = decode tok/s. That axis has no time dimension, so it
cannot scroll — which was precisely why v0.4 deleted the two per-backend sparklines ("a flat
series still scrolls"; an instantaneous value plotted against time reads as traffic in an idle
box, `app.js:136-140`, `app.css:184-188`).

* **Measured** = the bin points. `hot:true` solid (placement prices those verbatim),
  `hot:false` faded — measured but untrusted, consumers "MUST fall back"
  (`src/perf/include/llmp/perf/perf.hpp:90-91`). Hover keeps `samples` + `avg_out`, as the
  `.tbin` line already does.
* **Fit** = the `r(k)` polyline through `level_tps`, drawn only when `curve.fitted` and
  labeled *fit* (the card already prints `curve 1.00/k0.35`, `app.js:748-749`). Unfitted, the
  curve **is** the 1/k prior: dashed, labeled *prior 1/k (unfitted)*, never as data.
* **Guess** = the band `band_lo_tps·r(k)` … `band_hi_tps·r(k)` — `exp(μ±σ)` projected
  uncertainty, whose standing is the word `confidence: reliable|learning`, the same gate
  placement consults.
* **Must not be drawn:** a value at any k with no bin (absence, not interpolation), any
  extrapolation past the largest lived bin, the band as if it were measured, and class pooling
  as if it were per-box — `class`/`pool_level` and the curve `knot` are **not serialized**
  (`perf.cpp:694-699`), though the knot is the operator's `slots=`, which the page already has
  as `backends[].slots`.

**Implementation shape.** Inline SVG inside the existing `.tuner` area: no canvas, so the v0.4
zero-width-in-a-fragment trap (`app.js:1082`, git `d882b80`) cannot recur. Cadence is the slow
`/props` tier — bins are 600 s-half-life EWMAs and trust decays over 300 s — so it belongs to
the 10 s re-baseline, never a tick frame. Files: `src/ui/app.js`, `src/ui/app.css`,
`dashboard.html` help text. `tests/status/test_status.cpp`'s `TEST(test_render_stats)` (:780+)
is byte-exact and unaffected (perf merges downstream); the model's shapes are pinned by
`tests/integration/test_audit_measured.cpp`, and the page lane by
`tests/integration/test_dashboard_lane.cpp` — neither needs a new field, so a plot over what
exists changes no lane.

**Decisions.** One mini-plot per backend card with its own y-axis (matches the per-card `.tbin`
shape; `app.css:158-162` notes a cross-box figure would need a shared axis) **or** one curve
per class with a shared axis — the latter is the honest picture for a homogeneous fleet but
needs a server change first, because the class assignment is not in `/stats` at all. That
makes this entry the display half of "Pool same-spec machines into one model class".

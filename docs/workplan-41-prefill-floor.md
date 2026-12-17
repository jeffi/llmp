# llmp workplan — decision #41: price the prefill term honestly (the `prompt_ms` floor)

**Repo** `/Users/jeffi/agents/llmp`. As of the `v0.5.9` tag (2026-12-16), everything on this line
after `v0.5.8` is documentation — **no C++ changed**, and `docs/spec/` is untouched, so the binding
contract is exactly what v0.5.8 shipped.
**Cut this work as a new line `v0.6` from `main`** — see "Semver" at the bottom. Highest
existing decision number is **#40**, so this is **#41**.
**The live fleet's launch line is now `local-llmp.sh`** (git-ignored; it carries the operator's
API key, so never stage it). It changed on 2026-12-16 in two ways this plan must respect:
`speed=` went from the relative placeholders `2.0/1.0` to the boxes' measured solo tok/s
(`80` jaguar, `35` taddi-mason-*, from their own idle-probe medians 83/35), and the three
`taddi-mason-*` siblings are now `class=taddi`. **Therefore logs before 2026-12-16 14:04Z and logs
after it are not the same experiment**, and any fit that mixes them is fitting two priors.

**Step 0 has partial evidence already — read this before generating anything.** The operator's own
JSONL answers the cold-vs-warm question without a single new request. In
`audit-20261213c.jsonl` (515 requests, 41 h), splitting the `prompt_n ÷ prompt_ms` ratio by the
box's own reported reuse gives two populations that are nowhere near each other:

* **cold** (`prompt_n > 500`, `cache_n < 64`, n=27): median **1162 tok/s**;
* **warm** (`prompt_n ≤ 200`, `cache_n > 1 k`, n=169): median **62 tok/s**, at a median
  `prompt_ms` of **641 ms**.

A 641 ms floor over 200 tokens *is* a 62 tok/s "rate", so the arithmetic is already telling the
story this plan's §1 claims. What is missing is not data but the **fit** — per-backend
`prompt_ms ≈ f + prompt_n/r` with an intercept, cold/warm/joint, with `n` and R² printed next to
the ratio estimator's answer. Note also that the fleet's `prompt_n` median is 416 tokens against a
`cache_n` median of 115 458: the workload is nearly all warm, which is exactly why the ungated
ratio converged on 289 tok/s on a box that runs 1162.

**Read first:** `docs/spec/llmp/llmp-spec.md` §7.1 (the load/cache/measured tiers), §5.6
(perf model), `docs/spec/llmp/modules/perf.md` §3 (the limitation paragraph this plan
closes — it is written up as *not fixed*, with the reason), §6 (why cache warmth is a
real win), `AGENTS.md` (the non-negotiable environment rules).

## 1. The defect, in one paragraph

`core` prices a candidate's re-prefill as `t_pre = uncached_tok / prefill_tps`
(`src/core/src/policy.cpp:128-152`), and `CachePolicy` drops the §7.1 warm penalty for a
candidate only when that prefill estimate is hot (`policy.cpp:165-167`). `prefill_tps` is
the EWMA of the **ratio** `prompt_n ÷ (prompt_ms/1000)` over every sample with
`prompt_n > 0`, ungated (`src/perf/src/perf.cpp:160-168`, read at `:179-186`, rendered at
`:650`). But `prompt_ms` carries a **per-turn floor** — cache lookup, batch admission,
first token — measured near **0.33 s on a live box**. So:

* a turn that reused its whole prefix and re-evaluated a handful of tokens reports the
  ratio near 30 tok/s on the same box whose real-prefill turns report 737;
* the EWMA therefore converges on the workload's prompt-length **mix** (median 289 on the
  live fleet), not on the box's prefill speed;
* `t_pre` is overcharged **most where there is most to re-prefill**, inflating the price
  of moving against staying warm — the exact trade §7.1 replaced the binary penalty to
  price;
* the floor cuts from the other side too: a full cache hit is charged `t_pre ≈ 0` while
  the box spends the floor anyway. **Both errors bias toward cache glue.**

## 2. Step 0 — measure before deciding (no new traffic, ever)

The claim is falsifiable from logs that already exist: the JSONL `done` record carries
`prompt_n`, `prompt_ms`, `cache_n` (`src/status/src/view.cpp:182-183`) and
`scripts/tune-check.py` already reads them (`:360-361`).

Add a small offline analysis — either a subcommand of `scripts/tune-check.py` or a sibling
`scripts/prefill-fit.py` — that, per backend, regresses

```
prompt_ms ≈ f + prompt_n / r        (f = per-turn floor, s; r = true prefill tok/s)
```

and reports `f`, `r`, `n`, the R², and the **same numbers from the ratio estimator**
(median of `prompt_n/prompt_ms`) so the two answers sit side by side. Requirements, in
this repo's idiom:

* **Two-population fit**: fit cold turns (`cache_n ≈ 0`) and warm turns (`cache_n ≫ 0`)
  separately, then jointly. If cold-only `f ≈ 0` and joint `f ≈ 0.3 s`, the floor is real;
  if both come out `f ≈ 0`, the "floor" is a mix artifact and the whole fix is a gate.
  Print which case you are in — a fit with 6 points is not evidence (this is the same
  rule `tune-check.py` applies to its trend tables).
* **Weight by leverage, not by count**: an OLS on `(prompt_n, prompt_ms)` is dominated by
  the warm mass near the origin. Report the cold-branch fit and the joint fit; if they
  disagree, that disagreement is the finding.
* Assert against a **fixture** (a synthetic log with a known `f` and `r` plus a known mix)
  so the tool itself is pinned — `tune-check.py`'s `--json`-carries-the-replay precedent
  (commit `5666bfc`) is the pattern: the reader must be checkable against a known truth,
  not against an eyeball.
* Operator runs it on their own `audit-*.jsonl` / the live fleet's JSONL. **Do not send any
  request to `127.0.0.1:4000`** and do not try to reach fleet hosts (unresolvable here).

Deliverable of step 0: the numbers, and a one-line verdict — **floor real / mix artifact /
both**. Everything below branches on it.

## 3. The decision to write down as #41

| option | shape | verdict |
|---|---|---|
| **A — two-parameter estimator** | fit `f` and `r` per backend (class-pool `f`), expose `prefill_rate()` + `prefill_floor()`; `t_pre = floor + uncached/r` | recommended **if step 0 says the floor is real**: it fixes both biases with the machinery the module already has |
| **B — gate the ratio** | feed `bp.prefill` only samples with `prompt_n ≥ --prefill-min-tokens` (the sibling of `min_stream_tokens`, which the decode bins already keep and whose rejects the audit counts: `md.audit.rej_noise`, `len_rej` at `perf.cpp:150-159`) | honest *only* for the overcharge; leaves `t_pre ≈ 0` on a full hit, and throws away the warm mass rather than learning from it. Good fallback if the fit is unstable on a real fleet |
| **C — charge the floor as a constant** | keep the ratio, add `t_pre += cfg.prefill_floor` with an operator-set ms | one knob, no learning; acceptable as an interim if #41 needs to land before the fit is trustworthy |

Recommendation: **A, gated to the measured tier** (`Config::measured`), with B's gate
adopted for the lower tiers only if the operator wants the same fix at `--tune=load|cache`.
Reason: `perf.hpp:50-54` declares the lower tiers **byte-frozen** below `Config::measured`
— changing `bp.prefill` unconditionally silently changes `--tune=load` and `--tune=cache`
placement and breaks every pinned cold-golden in `tests/core/test_load_policy.cpp` /
`test_cache_policy.cpp`. If the operator prefers one behaviour at all tiers, that is a
deliberate amendment to the freeze and must be said out loud in the decision text.

## 4. Design of A, seam by seam

1. **Estimator** (`src/perf/src/perf.cpp`, `src/perf/include/llmp/perf/perf.hpp`).
   Mirror the `Curve` precedent (`perf.hpp:249-259`: `struct Curve {a1,a2,knot,fitted}`,
   `curve_locked()`, `ratio_at()`, and the doctrine "no fit anywhere ⇒ the formula's
   fallback verbatim"): add a per-backend `Prefill { double floor_s; double tps; uint64_t
   n; bool fitted; }`, updated from the same `(prompt_n, prompt_ms)` pairs `ingest()`
   already receives. Keep it a **slow-moving two-state estimate**, not a sliding-window
   regression over history: a small sufficient-statistic set (`Σx, Σy, Σx², Σxy, n`, each
   exponentially discounted by the existing `Ewma` half-life discipline) fits the module's
   "pure logic, injected clock, no history buffers" contract and round-trips to JSON.
   Degenerate cases are pinned, not assumed: `n < 2`, all-identical `prompt_n` (zero
   variance ⇒ no slope), `prompt_ms` underflow (the existing `sec > 0.0` guard at
   `perf.cpp:166`), negative `f` from noisy data (**clamp to 0 and mark `fitted=false`**,
   because a negative floor would *subsidise* moving).
2. **Reads** — `bool prefill_tps(name, out)` keeps its meaning (now: the fitted `r`, hot-
   gated as today) and a new `bool prefill_floor(name, out_s)` returns the floor, hot-
   gated by a **separate, larger** sample gate (a slope needs more evidence than a level).
   Both return `false` when there is nothing trustworthy — the callers own the fallback
   (the module's standing contract).
3. **`PlacementOracle`** (`src/core/include/llmp/core/policy.hpp`) gains
   `virtual bool prefill_floor(std::string_view, double&) const { return false; }` —
   defaulted so `tests/core`'s existing fake oracles and every lower tier compile and
   behave unchanged (a defaulted `false` is exactly "no floor known" ⇒ today's arithmetic).
   The app adapter (`src/app/main.cpp`, `PerfPlacementOracle`, ~`:220`) forwards it.
4. **`core` scoring** (`src/core/src/policy.cpp:128-152`) — one line of real change, in
   the tier that needs it:
   ```
   t_pre = floor + uncached_tok / pt         // floor known ⇒ the box's floor is billed
   ```
   Rules to honour: when `prefill_tps` is cold, `t_pre` stays 0 **and** the floor is not
   charged either (a half-known term is worse than an unknown one); `arithmetic_covers()`
   (`policy.cpp:165-167`) must not start dropping the warm penalty for a candidate whose
   floor is unmeasured — the priced trade requires both numbers; and the ALL-COLD path must
   stay `StaticWeightPolicy`-bit-identical, which the default `false` above guarantees.
   A full hit then costs `floor` instead of `0` — say so in §7.1's prose, because that is
   the visible behavior change: **a warm box keeps its conversation unless a rival is
   better by more than one floor, and a floor is now a real number in the score.**
5. **Persistence** — the state doc gains the sufficient statistics under the existing
   `prefill` key as **additive** fields (`ver` stays 1; unknown keys are ignored both ways,
   the M6b contract), and `load_json` seeds the fit so a restart does not relearn from
   zero. Round-trip exactness is a property to pin, the way the `measured` block's
   "un-projecting load seed" was (`tests/perf/test_perf*.cpp`).
6. **Observability** — `perf.prefill` in `/stats` (`perf.cpp:650` via `ewma_json`) gains
   `floor_ms`, `n`, `fitted`; the `EvTune*` family gains nothing (a floor crossing is not
   an edge worth an alert) but the audit (`perf.hpp:73-79` shape) gains a reject counter if
   option B is adopted. `scripts/tune-check.py`'s TURN-LEVEL note stops saying "the box's
   prefill report is the thing to doubt" and instead prints the fitted `f`/`r` it used —
   the reader must never quote a constant the tier did not hold (the exact lesson of
   `5666bfc`, which replaced an invented `tokens_est` window with a replay of the tier's
   own EWMA).

## 5. Testkit

`tools/mockllama`'s `timing_object()` computes `prompt_ms = uncached_chars * 1000 / speed`
(`tools/mockllama/main.cpp:498-533`) — **no floor at all**, so today's mocks can never
reproduce this. Add `--prefill-floor MS` (default 0 = today's behaviour, every existing
golden stands) and, ideally, `--prefill-floor-after N=MS` to model a box whose floor
changes. This is what makes the arithmetic provable instead of argued from a live log.

## 6. Tests

* `tests/perf/test_*.cpp` (fake clock): the estimator's arithmetic pinned **op-for-op by
  the test**, the `test_load_policy` "replicate the update and demand bit-identical"
  pattern; plus the degenerate cases in §4.1; plus snapshot→load→snapshot round-trip.
* `tests/core/test_measured_policy.cpp`: `t_pre = floor + uncached/r` exact doubles; floor
  unknown ⇒ today's value bit-identical; all-cold ⇒ `StaticWeightPolicy` bit-identical;
  a **warm-vs-move flip** pinned in floor units ("a rival must beat the incumbent by more
  than one floor"), which is the behavior a human will ask about.
* `tests/core/test_load_policy.cpp` / `test_cache_policy.cpp`: **add** the assertion that a
  defaulted oracle (no `prefill_floor`) reproduces the current doubles — the freeze test,
  and it fails loudly if anyone makes the new term unconditional.
* `tests/integration/test_tune_*.cpp` (RUN_SERIAL, mockllama fleet): one boot where box A
  has `--prefill-floor 330` and a big prompt and box B does not, proving placement changes
  for a cache-heavy prompt and does **not** change when the floor flag is off. Mind the
  existing serial/boot-storm doctrine (`CMakeLists.txt:210-225`) and keep every budget
  `latency()`-scaled.
* `scripts/` — a fixture-driven assertion for the step-0 fit (a synthetic log with known
  `f`/`r` and a stated mix), runnable without a fleet.

## 7. Docs, in the same commits

* `docs/spec/llmp/llmp-spec.md` §7.1 — the measured-tier paragraph gains the floor term
  and the "a warm box is defended by one floor" consequence; §5.6 gains the estimator and
  its gates; §9 gains any new flags (`--prefill-min-tokens`, `--prefill-floor` if C).
* `docs/spec/llmp/modules/perf.md` §3 — **replace the "Not fixed" paragraph** with the
  decision, its measured numbers, and the honest limits (what the floor is not: a queue
  measure, and not comparable across boxes with different `--cache-ram`).
* `docs/spec/llmp/modules/core.md` — `PlacementOracle`'s frozen surface gains the defaulted
  read.
* Decision ledger entry **#41** wherever the line keeps it (see #39/#40's wording style:
  the claim, the measurement that produced it, what was rejected and why).
* Never cite a `docs/findings-*.md` path from a shipped file (AGENTS.md); cite the
  measurement inline instead.

## 8. Semver, gates, release ritual

* A routing-behavior change is **not** a patch on this line: `CONTRIBUTING.md` reserves `Z`
  for "bug fixes on a line, no behavior changes". So: `git switch -c v0.6 main`, and ship
  `v0.6.0` when the gates are green.
* Gates: full `ctest` on `mac-debug-asan` (94 tests today, all green),
  `LLMP_TEST_SLACK=4 ctest --test-dir build/mac-tsan -L concurrency` (7), rebuild
  `mac-release`, `scripts/header-purity.sh` via ctest, and `scripts/ci.sh --tsan` locally
  before pushing.
* Release: bump `project(llmp VERSION …)` in `CMakeLists.txt` **only** (never write the
  version anywhere else), `release: v0.6.0` commit at the branch tip, `git tag -a`,
  push branch + tag, `git switch main && git merge --no-ff v0.6`, push `main`, then confirm
  CI green on **all three** runs (branch push, tag push, `main` push —
  `.github/workflows/ci.yml`).
* Push needs `GIT_TERMINAL_PROMPT=0`, a `timeout`, and
  `-c credential.helper= -c credential.https://github.com.helper='!gh auth git-credential'`.
* Commit messages: prose, `scope,v0.6:` prefixed, in the house voice (they read like an
  argument, not a changelog).

## 9. Environment, non-negotiable (from `AGENTS.md`)

A **production `llmp` runs on `:4000` and the operator runs on it**. Never kill by name
pattern, never `pkill`/`killall` anything matching `llmp`/`mockllama`, never send traffic
to `:4000` to "check" something. Probe instances bind 180xx-185xx, are launched with
`nohup … & echo $! > /tmp/x.pid`, and are stopped by the recorded PID only. Long jobs:
`nohup … > /tmp/out.log 2>&1 &`, then verify the job is alive before calling it running.

## 10. Definition of done

1. Step-0 numbers exist, are in the decision text, and say which case the fleet is in.
2. The estimator is gated, round-trips through the state file, and is pinned by a test
   that replicates its arithmetic.
3. `t_pre` charges the floor when both terms are known; all-cold is bit-identical; the
   lower-tier freeze has a test that fails if the gate is removed.
4. `mockllama --prefill-floor` exists and an integration test shows the flip.
5. `/stats` and `tune-check.py` report the `f`/`r` they used, never one they invented.
6. `perf.md` §3's "Not fixed" paragraph is gone, replaced by #41.
7. Green locally on the three presets, green on all three CI runs, `main` merged and
   pushed, `v0.6.0` tagged and pushed.

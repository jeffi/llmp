#!/usr/bin/env python3
"""prefill-fit.py — is the prefill `prompt_ms` floor real, or is it a prompt-length mix artifact?

`core` prices a candidate's re-prefill as `t_pre = uncached_tok / prefill_tps`, and
`prefill_tps` is the EWMA of the RATIO `prompt_n ÷ (prompt_ms/1000)` over every sample
with `prompt_n > 0` (`src/perf/src/perf.cpp:160-168`). If `prompt_ms` were pure
proportional cost, that ratio would be the box's prefill speed. On a caching fleet it
is not: a turn that re-evaluated 200 tokens reports hundreds of milliseconds, so the
ratio converges on the workload's prompt-length MIX, not on the box's rate — and a full
hit is priced at ~0 while the box spends time anyway (decision #41, the workplan at
`docs/workplan-41-prefill-floor.md`).

The floor hypothesis is a straight line, and logs already on disk are enough to test
it — this tool sends no request anywhere, ever:

    prompt_ms ≈ f + prompt_n / r        (f = per-turn floor in ms; r = true tok/s)

Per backend it OLS-fits that line WITH INTERCEPT, per population: cold turns
(`0 ≤ cache_n < --cold-max-cache`), warm turns (`cache_n ≥ --warm-min-cache`), the
MID band between them (reported, never silently dropped — the band's disagreement with
the tails is itself a finding), and joint over everything. Beside each fit it prints
the ratio estimator's own answer — the median of `prompt_n/(prompt_ms/1000)` over the
backend's samples, all of them and the `prompt_n > 500` subset only — so the fit and
the number placement actually prices sit side by side. If cold `f ≈ 0` and warm/joint
`f ≈ 0.3 s`, the "floor" is a mix artifact and the whole fix is a gate; if both
populations carry hundreds of ms of intercept, the floor is real and the estimator
needs a second parameter. The tool says which case it sees.

Honesty rules, because this table will be quoted in a decision:

  * Samples enter exactly as `perf.cpp` ingests them: `prompt_n > 0 && prompt_ms > 0`.
  * `cache_n` missing or −1 (upstream did not report — `src/status/src/view.cpp:182`)
    is its own bucket: skipped by the cold/mid/warm split, still counted in joint,
    because the pair is real evidence even when the reuse is unknown.
  * `n < 3` or zero `prompt_n`-variance ⇒ **unfittable**, printed as such; the tool
    never crashes on a thin population. With zero variance the LEVEL is still honest
    (`mean prompt_ms = f + x̄/r`), so a full-hit population (every `prompt_n` 1)
    recovers the floor as `level-only` and the rate stays unfittable.
  * A negative intercept is REPORTED NEGATIVE, flagged. The online estimator clamps a
    floor to 0 — correct for a price, since a negative floor would subsidise moving —
    but a measurement tool that clamps is how a bad fit reads as a good one.
  * A fit on n=6 is not evidence (tune-check's thin rule, reported-not-judged below
    8); an OLS on the raw pairs is dominated by the warm mass near the origin, which
    is why the cold branch is printed at all.
  * The model has NO k term: a turn prefilled while a sibling decodes sits ABOVE its
    own line, so a fleet with concurrency reads its floor high. Fits are per backend
    over all its traffic; that is the accepted limitation, stated here so nobody has
    to rediscover it from a residual plot.

Exit: 0 analysis produced; 1 log holds no usable prompt pair; 2 usage.
`--self-test` fits synthetic logs with a KNOWN f/r and a stated mix — and the
degenerate cases (n=2, zero variance, torn lines, `cache_n=−1`, full hits) — and
exits non-zero if recovery leaves truth: the reader is checkable against a known
truth, not an eyeball (the `--json`-carries-the-replay precedent, commit 5666bfc).
"""

import argparse
import json
import math
import random
import statistics
import sys
import tempfile

K_COLD_MAX_CACHE = 64      # cache_n below this ⇒ the turn reused (nearly) nothing
K_WARM_MIN_CACHE = 1024    # cache_n at or above this ⇒ the prefix was resident
K_MIN_FIT = 3              # 2 points draw any line: below this there is no fit (§2)
K_THIN = 8                 # tune-check's rule: report a thin fit, do not judge it
K_LONG_PROMPT = 500        # the step-0 evidence's "long turn" subset (workplan §2)
K_FLOOR_EPS = 100.0        # an intercept under this many ms is indistinguishable from 0

# The split in force; collect() reads these module constants so --backend-style
# knobs can retune it without threading thresholds through every call. The defaults
# are the step-0 spec's thresholds, and the self-test asserts against them.
K_COLD_MAX_CACHE_DEF = K_COLD_MAX_CACHE
K_WARM_MIN_CACHE_DEF = K_WARM_MIN_CACHE


def load(path):
    """Parse the stream. --log-json carries event records (with `ev`), plain log
    lines (ts/level/module/msg) and, if llmp died mid-write or stderr leaked into
    the file, non-JSON noise — audit-20261213a.jsonl opens with exactly one such
    line. A tool that dies on a torn byte is useless exactly when it is wanted."""
    events, noise, torn = [], 0, 0
    with open(path, "r", errors="replace") as fh:
        for line in fh:
            line = line.strip()
            if not line:
                continue
            try:
                rec = json.loads(line)
            except (ValueError, RecursionError):
                # ValueError: the usual torn/noise line. RecursionError: the
                # C scanner dives a Python frame per nesting level, so one
                # adversarial line of "[[[… hits the recursion limit and —
                # uncaught — took the whole analysis down with it (QA lane:
                # 60 000 brackets, exit 1 with a traceback; a loader that
                # dies on noise is useless exactly when it is wanted).
                torn += 1
                continue
            if not isinstance(rec, dict):
                torn += 1
            elif "ev" in rec:
                events.append(rec)
            else:
                noise += 1
    return events, noise, torn


def num(v):
    """A JSON number worth arithmetic (bool is an int subclass and never is one)."""
    return isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v)


def ols_fit(points):
    """OLS of prompt_ms on prompt_n WITH intercept, as a JSON-ready dict.

    The intercept f is the whole question, so the degenerate paths are answers, not
    crashes: too few points ⇒ unfittable; zero x-variance ⇒ no slope exists but the
    LEVEL is `f + x̄/r` (a full-hit box is exactly this case, and its level IS its
    floor plus a term small enough to name); a flat cloud ⇒ floor without a rate. A
    negative f is reported as fitted and flagged — the clamping belongs to the
    price, not to the measurement.
    """
    out = {"n": len(points), "f_ms": None, "slope_ms_per_tok": None, "r_tok_s": None,
           "r2": None, "fitted": False, "flags": []}
    if out["n"] < K_MIN_FIT:
        out["flags"].append(f"unfittable: n={out['n']} < {K_MIN_FIT}")
        return out
    xs = [p[0] for p in points]
    ys = [p[1] for p in points]
    xbar = sum(xs) / out["n"]
    ybar = sum(ys) / out["n"]
    # SQUARING BY MULTIPLICATION, on purpose: float ** 2 RAISES OverflowError
    # where float * returns inf, and an adversarial (or merely corrupt) log
    # with prompt_n in the 1e154 range took the whole analysis down with a
    # traceback (QA lane: prompt_n {1e154, 3e154, 5e154} → exit 1,
    # "Result too large"). The inf then lands in the honest isfinite(sxx)
    # answer below — an absurd population gets an honest non-answer, never
    # a crash. Keep this property if you refactor.
    sxx = sum((x - xbar) * (x - xbar) for x in xs)
    syy = sum((y - ybar) * (y - ybar) for y in ys)
    sxy = sum((x - xbar) * (y - ybar) for x, y in zip(xs, ys))
    if sxx <= 0.0 or not math.isfinite(sxx):
        # Every prompt_n identical: no slope exists. The mean y is still the box's
        # per-turn cost, f + xbar/r — for a full-hit population (x=1) that IS the
        # floor to within 1000/r ms, which is how "every turn reused everything"
        # measures the floor instead of measuring nothing.
        out["f_ms"] = ybar
        out["flags"].append(f"level-only: zero prompt_n variance (every prompt_n="
                            f"{xs[0]:g}); f_ms = mean prompt_ms = floor + x̄/r")
        return out
    slope = sxy / sxx
    f = ybar - slope * xbar
    ssres = sum((y - (f + slope * x)) * (y - (f + slope * x)) for x, y in zip(xs, ys))
    # R²: 1 − SSres/SStot. A flat y-cloud has no variance to explain, so the
    # correlation is undefined, not 1.0 — say so with None rather than flattering
    # the fit with a perfect score for predicting a constant nobody argued about.
    r2 = 1.0 - ssres / syy if syy > 0.0 else None
    out["f_ms"] = f
    out["slope_ms_per_tok"] = slope
    out["r2"] = r2
    out["fitted"] = True
    if f < 0.0:
        out["flags"].append("neg-f: intercept reported NEGATIVE; the online estimator "
                            "would clamp a floor to 0 — this tool reports the truth")
    if slope <= 0.0:
        out["flags"].append("no-slope: prompt_ms does not rise with prompt_n ⇒ no "
                            "positive rate exists; r_tok_s left empty")
    else:
        out["r_tok_s"] = 1000.0 / slope
    if out["n"] < K_THIN:
        out["flags"].append("thin: reported, not judged")
    return out


def median_ratio(points):
    """What today's estimator is fed, medalled rather than EWMA'd: the ratio
    prompt_n ÷ (prompt_ms/1000) in tok/s. The median because the question is what
    a typical sample says, and an EWMA's exact weighting is not reproducible
    offline without the timestamps the tier decayed on."""
    if not points:
        return {"n": 0, "median_tok_s": None}
    return {"n": len(points),
            "median_tok_s": statistics.median(1000.0 * x / y for x, y in points)}


def collect(events, backend=None):
    """Bucket the `done` records per backend into the four populations."""
    per = {}
    done = sampled = no_pair = 0
    for rec in events:
        if rec.get("ev") != "done":
            continue
        done += 1
        be = rec.get("backend")
        pn, pm = rec.get("prompt_n"), rec.get("prompt_ms")
        if not isinstance(be, str) or not be or not num(pn) or not num(pm) \
                or pn <= 0 or pm <= 0.0:
            no_pair += 1          # the exact filter perf.cpp:161 ingests on
            continue
        if backend and be != backend:
            continue
        g = per.setdefault(be, {"cold": [], "mid": [], "warm": [], "unknown": []})
        cn = rec.get("cache_n")
        if not num(cn) or cn < 0:
            g["unknown"].append((pn, pm))   # −1/missing = upstream didn't say
        elif cn < K_COLD_MAX_CACHE_DEF:
            g["cold"].append((pn, pm))
        elif cn < K_WARM_MIN_CACHE_DEF:
            g["mid"].append((pn, pm))
        else:
            g["warm"].append((pn, pm))
        sampled += 1
    return per, done, sampled, no_pair


def analyze(path, backend=None, floor_eps=K_FLOOR_EPS):
    """The whole analysis as data — --json prints it, --self-test asserts on it."""
    events, noise, torn = load(path)
    per, done, sampled, no_pair = collect(events, backend)
    backends = []
    for be in sorted(per):
        g = per[be]
        allpts = g["cold"] + g["mid"] + g["warm"] + g["unknown"]
        fits = {pop: ols_fit(g[pop]) for pop in ("cold", "mid", "warm")}
        fits["joint"] = ols_fit(allpts)
        backends.append({
            "backend": be,
            "fits": fits,
            "cache_unknown_n": len(g["unknown"]),
            "ratio_est": {
                "all": median_ratio(allpts),
                f"prompt_n_gt_{K_LONG_PROMPT}":
                    median_ratio([p for p in allpts if p[0] > K_LONG_PROMPT]),
            },
        })
    # The verdict, per the workplan's falsification rule: the floor is real if the
    # per-population fits (not the mix-blending joint one) carry an intercept well
    # past 0. Every fitted floor ≈ 0 IS the mix-artifact case, and saying so is the
    # tool's job — a verdict that only fires on the finding is a rubber stamp.
    evidence = [b["fits"][pop] for b in backends for pop in ("cold", "warm")
                if b["fits"][pop]["fitted"] and b["fits"][pop]["r_tok_s"]]
    if any(f["f_ms"] >= floor_eps for f in evidence):
        floors = [f["f_ms"] for f in evidence if f["f_ms"] >= floor_eps]
        verdict = (f"floor real — {len(floors)} population fit(s) of "
                   f"{len(evidence)} carry an intercept ≥ {floor_eps:g} ms "
                   f"({min(floors):.0f}–{max(floors):.0f} ms)")
    elif evidence:
        verdict = ("mix artifact — every population fit's intercept is within "
                   f"{floor_eps:g} ms of 0: the ratio says nothing a gate "
                   "would not fix")
    else:
        verdict = "inconclusive — no population has ≥3 points with prompt_n variance"
    return {
        "log": path,
        "model": "prompt_ms = f + prompt_n / r, OLS with intercept, per backend; "
                 "no k term (a concurrent prefill reads its floor high)",
        "thresholds": {"cold_max_cache_n": K_COLD_MAX_CACHE_DEF,
                       "warm_min_cache_n": K_WARM_MIN_CACHE_DEF,
                       "long_prompt_n": K_LONG_PROMPT,
                       "floor_eps_ms": floor_eps, "min_fit_n": K_MIN_FIT,
                       "thin_n": K_THIN},
        "event_records": len(events), "done_records": done, "noise_lines": noise,
        "torn_records": torn, "sampled": sampled, "done_without_pair": no_pair,
        "backends": backends, "verdict": verdict,
    }


def fmt(v, nd=1):
    return "—" if v is None else f"{v:.{nd}f}"


def render(res):
    """The human table. The ratio columns repeat on every population row on purpose:
    the point of the table is that ONE ratio per backend is being compared to FOUR
    different fits, and a layout that hides that hides the finding."""
    t = res["thresholds"]
    print(f"prefill-fit — {res['log']}")
    print(f"  {res['done_records']} done records; {res['sampled']} carry a prompt pair "
          f"(prompt_n>0, prompt_ms>0); {res['done_without_pair']} do not; "
          f"{res['torn_records']} torn, {res['noise_lines']} noise/log lines")
    pops = (("cold", f"cold 0≤cache<{t['cold_max_cache_n']}"),
            ("mid", f"mid {t['cold_max_cache_n']}≤cache<{t['warm_min_cache_n']}"),
            ("warm", f"warm cache≥{t['warm_min_cache_n']}"),
            ("joint", "joint (all pairs)"))
    for b in res["backends"]:
        ra = b["ratio_est"]["all"]["median_tok_s"]
        rl = b["ratio_est"][f"prompt_n_gt_{K_LONG_PROMPT}"]["median_tok_s"]
        print(f"\n{b['backend']}  ratio estimator today: median prompt_n/(prompt_ms/1000) "
              f"= {fmt(ra, 0)} tok/s over all {b['ratio_est']['all']['n']} samples, "
              f"{fmt(rl, 0)} over prompt_n>{K_LONG_PROMPT}")
        print(f"  {'population':<28}{'n':>6}{'f_ms':>10}{'tok/s':>10}{'R²':>8}"
              f"{'ratio-est':>11}{'ratio>500':>11}  flags")
        for key, label in pops:
            f = b["fits"][key]
            print(f"  {label:<28}{f['n']:>6}"
                  f"{fmt(f['f_ms']):>10}{fmt(f['r_tok_s'], 0):>10}{fmt(f['r2'], 4):>8}"
                  f"{fmt(ra, 0):>11}{fmt(rl, 0):>11}  {'; '.join(f['flags'])}")
        if b["cache_unknown_n"]:
            print(f"  note: {b['cache_unknown_n']} sample(s) report cache_n missing/−1 — "
                  "skipped by the split, included in joint")
    print(f"\nverdict: {res['verdict']}")


def self_test():
    """Pin the reader against a KNOWN truth, the way tune-check replays the tier's
    own EWMA rather than trusting an eyeball. Every population here is generated
    from f=350 ms + prompt_n/1250 tok/s with ±2% multiplicative noise and a stated
    cold/mid/warm mix, so a fit that recovers anything else is the tool's bug, not
    the fleet's. The degenerate files then demand the honest non-answers: n=2 is
    unfittable, zero variance is level-only, a full hit recovers the floor, a
    negative intercept comes back NEGATIVE and flagged, torn lines and cache_n=−1
    are counted and never crash the run."""
    fails = []

    def check(name, ok, detail=""):
        if not ok:
            fails.append(f"FAIL {name}: {detail}")

    def close(got, want, rel, absol, name):
        check(name, got is not None and abs(got - want) <= max(absol, rel * abs(want)),
              f"got {got}, want {want} ±max({absol}, {rel:.0%})")

    def done_rec(backend, pn, pm, cn):
        rec = {"ts": "2026-01-01T00:00:00Z", "ev": "done", "session": "s",
               "backend": backend, "status": 200, "prompt_n": pn, "prompt_ms": pm}
        if cn is not None:
            rec["cache_n"] = cn
        return json.dumps(rec)

    rnd = random.Random(41)
    f_true, r_true = 350.0, 1250.0

    def turn(x, c):
        y = (f_true + 1000.0 * x / r_true) * (1.0 + rnd.uniform(-0.02, 0.02))
        return done_rec("box-a", x, round(y, 1), c)

    with tempfile.TemporaryDirectory(prefix="prefill-fit-selftest-") as td:
        # ---- golden: known f, known r, stated mix, plus the noise a real log has.
        path = td + "/golden.jsonl"
        n_cold, n_mid, n_warm, n_unk = 90, 25, 70, 10
        lines = ["llmp: warning: --api-key is deprecated (stderr leaked in, as the "
                 "1213a audit opens)"]
        for _ in range(n_cold):
            lines.append(turn(rnd.randint(600, 4000), rnd.randint(0, 63)))
        for _ in range(n_mid):
            lines.append(turn(rnd.randint(200, 1000),
                              rnd.randint(K_COLD_MAX_CACHE_DEF, K_WARM_MIN_CACHE_DEF - 1)))
        for _ in range(n_warm):
            lines.append(turn(rnd.randint(5, 400), rnd.randint(K_WARM_MIN_CACHE_DEF,
                                                               200000)))
        for _ in range(n_unk):
            lines.append(turn(rnd.randint(5, 4000), -1))       # upstream silent
        lines.append('{"ts":"x","ev":"done","backend":"box-a","prompt_n":800,'
                     '"prompt_ms":990.4}')       # on-model, but cache_n key ABSENT
        lines += ['{"ev":"done","backend":"box-a","prompt_n":400,"broken',
                  "[1, 2, 3]",
                  done_rec("box-a", 0, 500.0, 5),               # prompt_n=0: no pair
                  done_rec("box-a", 500, -1, 5),                # prompt_ms=−1: no pair
                  '{"ts":"x","level":"info","module":"app","msg":"not an event"}']
        with open(path, "w") as fh:
            fh.write("\n".join(lines) + "\n")
        res = analyze(path)
        check("golden: counters", res["done_records"] == n_cold + n_mid + n_warm + n_unk + 3
              and res["sampled"] == n_cold + n_mid + n_warm + n_unk + 1
              and res["done_without_pair"] == 2
              and res["torn_records"] == 3 and res["noise_lines"] == 1,
              f"done={res['done_records']} sampled={res['sampled']} "
              f"no_pair={res['done_without_pair']} torn={res['torn_records']} "
              f"noise={res['noise_lines']}")
        b = res["backends"][0]
        for pop, rel_f, rel_r in (("cold", 0.08, 0.08), ("mid", 0.15, 0.15),
                                  ("warm", 0.10, 0.10), ("joint", 0.08, 0.08)):
            fit = b["fits"][pop]
            check(f"golden: {pop} fitted", fit["fitted"] and fit["r_tok_s"],
                  str(fit["flags"]))
            close(fit["f_ms"], f_true, rel_f, 30.0, f"golden: {pop} f_ms")
            close(fit["r_tok_s"], r_true, rel_r, 0.0, f"golden: {pop} r_tok_s")
            check(f"golden: {pop} R²", (fit["r2"] or 0) > 0.95, str(fit["r2"]))
        check("golden: cache_unknown counted", b["cache_unknown_n"] == n_unk + 1,
              str(b["cache_unknown_n"]))
        ra = b["ratio_est"]["all"]["median_tok_s"]
        rl = b["ratio_est"][f"prompt_n_gt_{K_LONG_PROMPT}"]["median_tok_s"]
        check("golden: ungated ratio is mix-poisoned BELOW truth",
              ra is not None and ra < 0.8 * r_true, f"{ra} vs {r_true}")
        check("golden: long-turn ratio STILL below truth (the floor contaminates it)",
              rl is not None and 0.70 * r_true < rl < 0.98 * r_true, f"{rl} vs {r_true}")
        check("golden: verdict says floor real", res["verdict"].startswith("floor real"),
              res["verdict"])

        # ---- degenerate: thin, flat, silent, and negative answers stay non-crashes.
        path = td + "/degenerate.jsonl"
        lines = [done_rec("n2", x, f_true + 1000.0 * x / r_true, 3)
                 for x in (600, 3000)]                      # exactly 2 points
        lines += [done_rec("flat-x", 100, 500.0 + i, K_WARM_MIN_CACHE)
                  for i in range(5)]                        # zero prompt_n variance
        lines += [done_rec("flat-y", 100 + 50 * i, 500.0, K_WARM_MIN_CACHE)
                  for i in range(5)]                        # no slope in the cloud
        lines += [done_rec("silent", -1, -1.0, -1) for _ in range(4)]  # no pairs at all
        # A concave-looking-on-paper truth: f=−2467 ms (the shape the 1213c audit
        # really shows on one cold population) — the tool must NOT clamp it away.
        lines += [done_rec("neg-f", x, -2467.0 + 0.99 * x, 7)
                  for x in range(2800, 5200, 60)]
        with open(path, "w") as fh:
            fh.write("\n".join(lines) + "\n")
        res = analyze(path)
        got = {b["backend"]: b for b in res["backends"]}
        check("silent backend is absent, not empty-tabled", "silent" not in got)
        fit = got["n2"]["fits"]["cold"]
        check("n=2 is unfittable, not a line",
              not fit["fitted"] and any("unfittable" in fl for fl in fit["flags"]),
              str(fit["flags"]))
        fit = got["flat-x"]["fits"]["warm"]
        check("zero variance ⇒ level-only floor, no rate",
              not fit["fitted"] and fit["f_ms"] is not None and fit["r_tok_s"] is None
              and any("level-only" in fl for fl in fit["flags"])
              and abs(fit["f_ms"] - 502.0) < 1.0, str(fit))
        fit = got["flat-y"]["fits"]["warm"]
        check("flat y ⇒ floor without a rate",
              fit["fitted"] and fit["r_tok_s"] is None and fit["f_ms"] == 500.0
              and any("no-slope" in fl for fl in fit["flags"]), str(fit))
        fit = got["neg-f"]["fits"]["cold"]
        check("negative intercept is REPORTED negative",
              fit["fitted"] and fit["f_ms"] < 0
              and any("neg-f" in fl for fl in fit["flags"]), str(fit))
        close(fit["f_ms"], -2467.0, 0.02, 0.0, "neg-f magnitude")
        close(fit["r_tok_s"], 1000.0 / 0.99, 0.02, 0.0, "neg-f rate")

        # ---- full hits: every prompt_n=1 ⇒ no slope can exist, yet the floor is
        # exactly what that population measures (mean ms = f + 1/r ≈ f).
        path = td + "/fullhit.jsonl"
        f_hit, r_hit = 330.0, 5000.0
        lines = [done_rec("hitbox", 1,
                          round(f_hit + 1000.0 / r_hit + rnd.uniform(-0.5, 0.5), 1),
                          50000) for _ in range(30)]
        with open(path, "w") as fh:
            fh.write("\n".join(lines) + "\n")
        fit = analyze(path)["backends"][0]["fits"]["warm"]
        check("full hits (prompt_n=1) recover the floor as level-only",
              not fit["fitted"] and fit["r_tok_s"] is None
              and fit["f_ms"] is not None and abs(fit["f_ms"] - (f_hit + 1000.0 / r_hit)) < 2.0,
              str(fit))

    if fails:
        for f in fails:
            print(f, file=sys.stderr)
        print(f"prefill-fit self-test: {len(fails)} FAILURE(S)", file=sys.stderr)
        return 1
    print("prefill-fit self-test: golden mix recovers f=350ms r=1250tok/s within "
          "tolerance; n=2, zero variance, flat cloud, negative intercept, torn "
          "lines and cache_n=−1 all answered honestly; full hits recover the floor.")
    return 0


def main():
    ap = argparse.ArgumentParser(
        description="Fit prompt_ms ≈ f + prompt_n/r per backend from the JSONL audit "
                    "stream and print it beside the ratio estimator's answer, to say "
                    "whether the prefill floor is real or a prompt-length mix "
                    "artifact (decision #41 step 0). Reads logs only — it sends "
                    "nothing to any port.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="The fit is per backend; a class-pooled floor (three same-spec "
               "siblings as one evidence set) is the estimator's problem, not this "
               "reader's — aggregate by summing sufficient statistics if you want "
               "it here. Exit: 0 analysis produced; 1 no usable prompt pair; "
               "2 usage; --self-test: 0 pass, 1 fail.")
    ap.add_argument("log", nargs="?", help="JSONL stream (llmp --log-json output)")
    ap.add_argument("--backend", help="restrict the analysis to one backend")
    ap.add_argument("--cold-max-cache", type=int, default=K_COLD_MAX_CACHE,
                    metavar="N", help=f"cache_n below N is a cold turn "
                    f"(default {K_COLD_MAX_CACHE})")
    ap.add_argument("--warm-min-cache", type=int, default=K_WARM_MIN_CACHE,
                    metavar="N", help=f"cache_n at or above N is a warm turn "
                    f"(default {K_WARM_MIN_CACHE})")
    ap.add_argument("--floor-eps", type=float, default=K_FLOOR_EPS, metavar="MS",
                    help=f"an intercept under this many ms counts as ≈0 for the "
                    f"verdict (default {K_FLOOR_EPS:g})")
    ap.add_argument("--json", action="store_true", help="machine-readable output")
    ap.add_argument("--self-test", action="store_true",
                    help="fit synthetic logs with known truth and assert recovery")
    args = ap.parse_args()

    if args.self_test:
        return self_test()
    if not args.log:
        ap.error("a JSONL log is required (or --self-test)")
    if args.warm_min_cache <= args.cold_max_cache:
        ap.error("--warm-min-cache must exceed --cold-max-cache (the mid band "
                 "would be empty or inverted)")
    global K_COLD_MAX_CACHE_DEF, K_WARM_MIN_CACHE_DEF
    K_COLD_MAX_CACHE_DEF = args.cold_max_cache
    K_WARM_MIN_CACHE_DEF = args.warm_min_cache

    try:
        res = analyze(args.log, args.backend, args.floor_eps)
    except OSError as exc:
        print(f"prefill-fit: cannot read {args.log}: {exc}", file=sys.stderr)
        return 2
    if not res["sampled"]:
        print(f"prefill-fit: {args.log} holds no done record with prompt_n>0 and "
              f"prompt_ms>0 — nothing to fit.", file=sys.stderr)
        print("  A done record carries the prompt pair only when the backend "
              "reported it\n  (llmp stamps −1 when upstream stayed silent: "
              "src/status/src/view.cpp:182).", file=sys.stderr)
        return 1
    if args.json:
        print(json.dumps(res, indent=1))
    else:
        render(res)
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""prefill_fit_attacks.py — the QA lane's adversarial battery for
scripts/prefill-fit.py (decision #41 wave 2). The C++ estimator has its
attack file (tests/perf/test_prefill_attacks.cpp); this is the same posture
against the offline reader: every scenario runs the REAL script as a fresh
subprocess (the contract is exit codes and stdout, not just return values)
against adversarial JSONL synthesized under a temp dir, and asserts the
documented answers: honest numbers where data exists, honest non-answers
where it does not, no traceback ever.

Two of these cases are crash regressions, found by this lane and fixed with
it (commit `fix,v0.6: prefill-fit.py ...`):
  * prompt_n finite-but-huge (1e154 range): (x − x̄) ** 2 raises
    OverflowError where * returns inf — the analysis died with a traceback
    over a population that merely deserved its honest level-only answer;
  * one noise line of 60 000 nested brackets: json.loads raises
    RecursionError (per-nesting Python frames), which the loader's
    `except ValueError` never caught — one hostile line killed the run.

Run:  python3 tests/attacks/prefill_fit_attacks.py    (exit 0 ⇒ all held)
Exit: 0 all attacks held; 1 an attack found a miss (per-case FAIL lines).
Writes nothing outside a TemporaryDirectory. Sends nothing to any port.
"""

import json
import os
import subprocess
import sys
import tempfile
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
SCRIPT = os.path.join(ROOT, "scripts", "prefill-fit.py")

FAILS = []


def check(name, ok, detail=""):
    print(("  ok   " if ok else "  FAIL ") + name + ("" if ok else f" — {detail}"))
    if not ok:
        FAILS.append(name)


def run(args):
    return subprocess.run([sys.executable, SCRIPT, *args],
                          capture_output=True, text=True, timeout=180)


def write(td, name, lines, newline="\n"):
    path = os.path.join(td, name)
    with open(path, "w", newline=newline) as fh:
        fh.write(newline.join(lines) + newline)
    return path


def done(backend, pn, pm, cn=None):
    rec = {"ts": "2026-01-01T00:00:00Z", "ev": "done", "session": "s",
           "backend": backend, "status": 200, "prompt_n": pn, "prompt_ms": pm}
    if cn is not None:
        rec["cache_n"] = cn
    return json.dumps(rec)


def strict_json(text):
    """Parse, REJECTING Infinity/NaN tokens — a --json document a strict
    reader (jq -e, RFC 8259) cannot open is not machine-readable output."""
    def boom(const):
        raise ValueError(f"non-JSON constant in output: {const}")
    return json.loads(text, parse_constant=boom)


# ---------------------------------------------------------------------------
def attack_crash_regressions(td):
    print("crash regressions (the two the fix commit ships pins for):")
    # (a) finite-but-huge prompt_n: honest level-only answer, never a crash.
    path = write(td, "huge.jsonl", [
        done("box", 1e154, 900.0, 1),
        done("box", 3e154, 1100.0, 1),
        done("box", 5e154, 1400.0, 1),
    ])
    r = run([path, "--json"])
    check("huge finite prompt_n exits 0 (pre-fix: OverflowError traceback)",
          r.returncode == 0 and not r.stderr, f"exit {r.returncode} {r.stderr[:120]}")
    if r.returncode == 0:
        res = strict_json(r.stdout)
        cold = res["backends"][0]["fits"]["cold"]
        check("huge prompt_n answers level-only, not a line",
              not cold["fitted"] and any("level-only" in fl for fl in cold["flags"]),
              str(cold))
    # (b) one deeply-nested noise line: counted torn, the run survives.
    path = write(td, "nest.jsonl", [
        "[" * 60000 + "]" * 60000,
        done("box", 1000, 900.0, 1),
    ])
    r = run([path, "--json"])
    check("60k-deep noise line exits 0 (pre-fix: RecursionError traceback)",
          r.returncode == 0 and not r.stderr, f"exit {r.returncode} {r.stderr[:120]}")
    if r.returncode == 0:
        res = strict_json(r.stdout)
        check("the hostile line lands in torn_records, the good record survives",
              res["torn_records"] == 1 and res["sampled"] == 1, str(res)[:200])


def attack_typed_lies(td):
    print("typed lies about the pair (perf.cpp ingests on prompt_n>0 && prompt_ms>0 —")
    print("the reader must bucket everything else exactly like upstream silence):")
    cases = {
        "all-null": done("b", None, None, None),
        "ms-string": done("b", 900, "500.0", 1),
        "pn-string": done("b", "900", 500.0, 1),
        "ms-zero": done("b", 900, 0.0, 1),
        "pn-zero": done("b", 0, 500.0, 1),
        "pn-negative": done("b", -5, 500.0, 1),
        "pn-bool": done("b", True, 500.0, 1),
        "ms-bool": done("b", 900, False, 1),
        "ms-nan": done("b", 900, float("nan"), 1),
        "ms-inf": done("b", 900, float("inf"), 1),
        "pn-inf": done("b", float("inf"), 500.0, 1),
        "pn-1e400": done("b", 1e400, 500.0, 1),          # parses to inf
        "backend-null": done(None, 900, 500.0, 1),
        "backend-num": done(7, 900, 500.0, 1),
    }
    path = write(td, "lies.jsonl", list(cases.values()) + [done("good", 800, 500.0, 2)])
    r = run([path, "--json"])
    check("a log of lies still analyzes (exit 0)", r.returncode == 0,
          f"exit {r.returncode} {r.stderr[:150]}")
    if r.returncode == 0:
        res = strict_json(r.stdout)
        check("every lie is no_pair, only the honest record is sampled",
              res["sampled"] == 1 and res["done_without_pair"] == len(cases)
              and res["done_records"] == len(cases) + 1,
              f"sampled={res['sampled']} no_pair={res['done_without_pair']}")
        check("NaN/Infinity never leak into the pair (no fabricated fit)",
              res["backends"] == [] or
              all(b["backend"] == "good" for b in res["backends"]),
              str([b["backend"] for b in res["backends"]]))
    # cache_n lies bucket separately: unknown, not cold (−1 is silence).
    path = write(td, "cache-lies.jsonl", [
        done("b", 900, 500.0, -1), done("b", 1000, 600.0, None),
        done("b", 1100, 700.0, True), done("b", 1200, 800.0, float("inf")),
        done("b", 1300, 900.0, "1024"),
    ])
    r = run([path, "--json"])
    if r.returncode == 0:
        res = strict_json(r.stdout)
        b = res["backends"][0]
        check("cache_n −1/missing/bool/inf/string ⇒ unknown bucket, never cold",
              b["cache_unknown_n"] == 5 and
              b["fits"]["cold"]["n"] == 0 and b["fits"]["joint"]["n"] == 5,
              str(b["cache_unknown_n"]))
    else:
        check("cache lies analyze", False, f"exit {r.returncode} {r.stderr[:150]}")


def attack_naming_and_noise(td):
    print("names, encodings, and stream noise:")
    names = ["böx-ünicode", "箱-Ａ", "🦙-box", "box with spaces", "a\"b"]
    lines = [done(n, 900 + i, 500.0 + i, 1) for i, n in enumerate(names)]
    path = write(td, "names.jsonl", lines)
    r = run([path, "--json"])
    ok = r.returncode == 0
    got = [] if not ok else [b["backend"] for b in strict_json(r.stdout)["backends"]]
    check("unicode/space/quote backend names group per name, none crash",
          ok and sorted(got) == sorted(names), f"exit {r.returncode} got {got}")
    if ok:
        r = run([path, "--backend", "box with spaces", "--json"])
        b = strict_json(r.stdout)["backends"]
        check("--backend matches a name with spaces",
              r.returncode == 0 and len(b) == 1 and b[0]["backend"] == "box with spaces",
              f"exit {r.returncode}")
    # CRLF: same records, same counts.
    lf = write(td, "lf.jsonl", lines)
    crlf = os.path.join(td, "crlf.jsonl")
    with open(crlf, "w", newline="") as fh:
        fh.write("\r\n".join(lines) + "\r\n")
    a = strict_json(run([lf, "--json"]).stdout)
    b = strict_json(run([crlf, "--json"]).stdout)
    check("CRLF parses identical to LF",
          a["sampled"] == b["sampled"] == len(names) and
          a["torn_records"] == b["torn_records"] == 0,
          f"crlf sampled {b['sampled']} torn {b['torn_records']}")
    # UTF-8 BOM: pinned OBSERVED behavior — the first line is noise (the
    # strict parser rejects the BOM char), which is the honest answer:
    # counted, skipped, no crash, no fabricated record.
    bom = os.path.join(td, "bom.jsonl")
    with open(bom, "w", encoding="utf-8-sig") as fh:
        fh.write("\n".join(lines) + "\n")
    r = run([bom, "--json"])
    res = strict_json(r.stdout) if r.returncode == 0 else None
    check("BOM header degrades to torn (counted, not fatal) — observed pin",
          res is not None and res["torn_records"] == 1 and
          res["sampled"] == len(names) - 1, str(res and res["torn_records"]))
    # noise, arrays, bare scalars: all counted, none fatal.
    path = write(td, "noise.jsonl", [
        "llmp: warning: stderr leaked in", "[1, 2, 3]", "42", '"a string"',
        '{"ev":"done"',                                    # torn mid-record
        '{"ev":"done","backend":"x"}',                      # event, no pair
        done("x", 900, 500.0, 1),
    ])
    r = run([path, "--json"])
    res = strict_json(r.stdout) if r.returncode == 0 else None
    check("mixed noise/torn/valid lines analyze with honest counters",
          res is not None and res["sampled"] == 1 and res["torn_records"] == 5
          and res["noise_lines"] == 0,
          str(res and (res["sampled"], res["torn_records"], res["noise_lines"])))


def attack_exit_contract(td):
    print("the documented exit contract (0 analysis; 1 nothing to fit; 2 usage):")
    path = write(td, "emptyish.jsonl", ["not json at all", "", "   "])
    r = run([path])
    check("no usable pair ⇒ exit 1 with the guidance message",
          r.returncode == 1 and "no done record" in r.stderr, f"exit {r.returncode}")
    r = run([])
    check("no arguments ⇒ exit 2 (usage)", r.returncode == 2, f"exit {r.returncode}")
    path = write(td, "one.jsonl", [done("x", 900, 500.0, 1)])
    r = run([path, "--warm-min-cache", "10", "--cold-max-cache", "20"])
    check("inverted cache bands ⇒ exit 2 (usage), never an empty table",
          r.returncode == 2, f"exit {r.returncode}")
    r = run([os.path.join(td, "does-not-exist.jsonl")])
    check("missing file ⇒ exit 2 with the read error", r.returncode == 2,
          f"exit {r.returncode}")
    r = run(["--self-test"])
    check("--self-test still passes after the fixes", r.returncode == 0,
          r.stderr[:150])


def attack_scale(td):
    print("scale (>10k samples — the reader must stay a second-tier script):")
    import random
    rnd = random.Random(41)
    lines = []
    for i in range(20000):
        be = f"box-{i % 4}"
        cn = rnd.choice([-1, rnd.randint(0, 63), rnd.randint(64, 1023),
                         rnd.randint(1024, 50000)])
        lines.append(done(be, rnd.randint(1, 4000), rnd.uniform(100, 4000), cn))
    path = write(td, "big.jsonl", lines)
    t0 = time.monotonic()
    r = run([path, "--json"])
    dt = time.monotonic() - t0
    ok = r.returncode == 0 and strict_json(r.stdout)["sampled"] == 20000
    check(f"20 000 records across 4 backends analyze in {dt:.2f}s",
          ok and dt < 20.0, f"exit {r.returncode} {dt:.2f}s")
    check("output is strict JSON (no Infinity/NaN tokens leak)", ok,
          r.stderr[:120])


def main():
    with tempfile.TemporaryDirectory(prefix="prefill-fit-attacks-") as td:
        attack_crash_regressions(td)
        attack_typed_lies(td)
        attack_naming_and_noise(td)
        attack_exit_contract(td)
        attack_scale(td)
    if FAILS:
        print(f"\nprefill-fit attacks: {len(FAILS)} FAILURE(S): {FAILS}")
        return 1
    print("\nprefill-fit attacks: all held — honest answers, honest "
          "non-answers, no traceback, documented exits.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env bash
# llmp CI (00-infra.md §5). The local macOS run is the gating path;
# Ubuntu (--gcc / --docker) runs on GitHub Actions (ubuntu-24.04 runners
# satisfy the decision #19c Linux host; --docker reproduces it locally).
set -euo pipefail
cd "$(dirname "$0")/.."

RUN_GCC=0 RUN_DOCKER=0 RUN_TSAN=0 RUN_SWEEP=1
for a in "$@"; do
  case "$a" in
    --gcc) RUN_GCC=1 ;;
    --docker) RUN_DOCKER=1; RUN_GCC=1 ;;
    --tsan) RUN_TSAN=1 ;;
    --skip-sweep) RUN_SWEEP=0 ;;
    -h|--help) echo "usage: scripts/ci.sh [--gcc] [--docker] [--tsan] [--skip-sweep]"; exit 0 ;;
    *) echo "unknown arg: $a" >&2; exit 2 ;;
  esac
done

if [[ $RUN_DOCKER == 1 ]]; then
  exec docker run --rm -v "$PWD":/src -w /src ubuntu:24.04 bash -c \
    'apt-get update -qq && apt-get install -y -qq build-essential cmake ninja-build >/dev/null && scripts/ci.sh --gcc --skip-sweep'
fi

run_preset() {
  local preset="$1"
  echo "==> configure ${preset} (-Werror on)"
  cmake --preset "${preset}" -DLLMP_WERROR=ON
  echo "==> build ${preset}"
  cmake --build --preset "${preset}" --parallel
  echo "==> ctest ${preset}"
  # SLACK stays overridable so constrained CI hosts (2-core runners) can
  # raise it via env; the per-test --timeout only turns HANGS into failures.
  # Flat 240 s, derived from OBSERVED COMPLETIONS, not from wait-budget
  # arithmetic (either direction). Slowest test ever observed COMPLETING:
  # 24.4 s (header_purity, Ubuntu slack 4); tune_load completes in 5.2-7.7 s,
  # concurrency_sweep 10-21 s at slack 8 — 240 s is ~10x the worst completed
  # run. #4's slack-scaled net (240s x slack) was falsified by its own data:
  # kills landed AT each raised cap (240/480/1920: runs 46167053512,
  # 46169278688, 46171195545), proportional to nothing legitimate. The naive
  # opposite ("no slow-but-live band exists") was ALSO falsified (run
  # 46177940938): tune_load's 240.05 s kill carried a live [ RUN ] trace with
  # ZERO FAIL lines — every completed wait finished INSIDE its budget, i.e.
  # the suite's requests crawled ~80 s each (vs ~1 s of mock work) while the
  # other 75 tests ran normal times. No net can upper-bound such a crawl by
  # arithmetic; the answer to it is observability (testkit unitbuf, [ SLOW ]
  # span lines) and isolation (RUN_SERIAL fleet suites), not a bigger cap.
  # If a test ever COMPLETES above 240 s, that observation — not a formula —
  # is the warrant for a new constant. Real bounds stay the in-test
  # latency() gates and progress watchdogs; the job-level timeout is the
  # backstop. Override with LLMP_TEST_TIMEOUT.
  # Hangwatch (testkit): at 190 s a silent run dumps the wedged
  # main-thread BACKTRACE and exits 124 at 205 s — inside the 240 s net,
  # so ctest prints the stack as test output instead of reporting a
  # silent Timeout. Four blind kills proved bounded-wait bookkeeping
  # cannot explain this hang; the stack either ends the hunt or becomes
  # the new evidence.
  LLMP_HANGWATCH_SECONDS="${LLMP_HANGWATCH_SECONDS:-190}" \
  LLMP_TEST_SLACK="${LLMP_TEST_SLACK:-4}" ctest --test-dir "build/${preset}" \
    --output-on-failure --parallel --timeout "${LLMP_TEST_TIMEOUT:-240}"
}

if [[ $RUN_GCC == 1 ]]; then
  run_preset ubuntu-gcc-debug-asan   # best-effort path (not gating yet)
else
  run_preset mac-debug-asan          # the gating path
fi

if [[ $RUN_TSAN == 1 ]]; then
  preset=mac-tsan
  [[ $RUN_GCC == 1 ]] && preset=ubuntu-gcc-tsan
  echo "==> tsan build ${preset}"
  cmake --preset "${preset}"
  cmake --build --preset "${preset}" --parallel
  # concurrency-labeled suites only. Flat 240 s per-test hang net, same
  # observed-completion doctrine as the main pass (healthy TSan'd
  # concurrency runs are single-digit-to-~10 s; nothing has ever completed
  # above 240 s). The in-test stall watchdogs (progress-relative,
  # latency()-scaled) remain the real deadlock nets.
  # NOTE(M2): capture the list first — `ctest -N | grep -q` under
  # `set -o pipefail` false-negatives when grep exits early and ctest gets
  # SIGPIPE (latent at M0: no concurrency tests existed to trigger it).
  tsan_list=$(ctest --test-dir "build/${preset}" -N -L concurrency 2>/dev/null || true)
  if printf '%s\n' "${tsan_list}" | grep -q 'Test *#'; then
    tsan_slack="${LLMP_TEST_SLACK:-4}"
    tsan_timeout="${LLMP_TSAN_TIMEOUT:-240}"
    LLMP_TEST_SLACK="${tsan_slack}" ctest --test-dir "build/${preset}" -L concurrency \
      --timeout "${tsan_timeout}" --output-on-failure
  else
    echo "==> tsan: no concurrency-labeled tests yet — skipping run"
  fi
fi

# GCC portability sweep (M1 "clang & gcc" gate support). macOS-local early
# warning: self-skips when no real g++ is present, and relies on
# build/mac-debug-asan/generated (always configured by the paths above), so
# Linux CI hosts pass --skip-sweep — they gate on a real Ubuntu GCC build.
if [[ $RUN_SWEEP == 1 ]]; then
  echo "==> gcc portability sweep"
  scripts/gcc-portability.sh
fi

echo "ci: OK"

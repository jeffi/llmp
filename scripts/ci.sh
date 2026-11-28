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
  # The cap MUST exceed the largest legitimate slack-scaled internal budget
  # sum, or a slow-but-live test dies as Timeout — the exact failure mode
  # the fixed 10 s TSan cap had (issue #2), which a 60 s/slack-unit cap
  # re-introduced: run 46167053512 killed test_tune_load at 240.09 s on the
  # slack-4 Ubuntu job while its own gates (three boots at latency(15000),
  # stream awaits at latency(30000)) were still inside budget — a
  # legitimate ~700 s budget at slack 4. 240 s per slack unit, floor 240:
  # slack 4 → 960 s, 8 → 1920 s; the job-level timeout remains the backstop
  # for the pathological case. Override with LLMP_TEST_TIMEOUT.
  cap_default=$(awk -v s="${LLMP_TEST_SLACK:-4}" 'BEGIN{c=int(s*240); if (c<240) c=240; print c}')
  LLMP_TEST_SLACK="${LLMP_TEST_SLACK:-4}" ctest --test-dir "build/${preset}" \
    --output-on-failure --parallel --timeout "${LLMP_TEST_TIMEOUT:-${cap_default}}"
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
  # concurrency-labeled suites only. Per-test cap is slack-derived, NOT a
  # fixed 10 s (issue #2): slack-aware budgets (the fuzz storm's progress
  # watchdog, latency()-bounded gates) must stay UNDER the ctest cap on the
  # host's own slack, or slow-but-live tests die as Timeout. The in-test
  # stall watchdogs remain the real deadlock nets. Same doctrine as the
  # main pass: cap = 240 s per slack unit (floor 240) — a live TSan'd storm
  # outlives 10×slack by design; only wedges stop making progress.
  # NOTE(M2): capture the list first — `ctest -N | grep -q` under
  # `set -o pipefail` false-negatives when grep exits early and ctest gets
  # SIGPIPE (latent at M0: no concurrency tests existed to trigger it).
  tsan_list=$(ctest --test-dir "build/${preset}" -N -L concurrency 2>/dev/null || true)
  if printf '%s\n' "${tsan_list}" | grep -q 'Test *#'; then
    tsan_slack="${LLMP_TEST_SLACK:-4}"
    tsan_timeout="${LLMP_TSAN_TIMEOUT:-$(awk -v s="${tsan_slack}" 'BEGIN{c=int(s*240); if (c<240) c=240; print c}')}"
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

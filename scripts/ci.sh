#!/usr/bin/env bash
# llmp CI (00-infra.md §5). The local macOS run is the gating path;
# Ubuntu (--gcc / --docker) is best-effort until a Linux host exists
# (llmp README decision #19c).
set -euo pipefail
cd "$(dirname "$0")/.."

RUN_GCC=0 RUN_DOCKER=0 RUN_TSAN=0
for a in "$@"; do
  case "$a" in
    --gcc) RUN_GCC=1 ;;
    --docker) RUN_DOCKER=1; RUN_GCC=1 ;;
    --tsan) RUN_TSAN=1 ;;
    -h|--help) echo "usage: scripts/ci.sh [--gcc] [--docker] [--tsan]"; exit 0 ;;
    *) echo "unknown arg: $a" >&2; exit 2 ;;
  esac
done

if [[ $RUN_DOCKER == 1 ]]; then
  exec docker run --rm -v "$PWD":/src -w /src ubuntu:24.04 bash -c \
    'apt-get update -qq && apt-get install -y -qq build-essential cmake ninja-build >/dev/null && scripts/ci.sh --gcc'
fi

run_preset() {
  local preset="$1"
  echo "==> configure ${preset} (-Werror on)"
  cmake --preset "${preset}" -DLLMP_WERROR=ON
  echo "==> build ${preset}"
  cmake --build --preset "${preset}" --parallel
  echo "==> ctest ${preset}"
  LLMP_TEST_SLACK=4 ctest --test-dir "build/${preset}" --output-on-failure --parallel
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
  # concurrency-labeled suites only, 10 s deadlock watchdog per test
  # NOTE(M2): capture the list first — `ctest -N | grep -q` under
  # `set -o pipefail` false-negatives when grep exits early and ctest gets
  # SIGPIPE (latent at M0: no concurrency tests existed to trigger it).
  tsan_list=$(ctest --test-dir "build/${preset}" -N -L concurrency 2>/dev/null || true)
  if printf '%s\n' "${tsan_list}" | grep -q 'Test *#'; then
    LLMP_TEST_SLACK=4 ctest --test-dir "build/${preset}" -L concurrency \
      --timeout 10 --output-on-failure
  else
    echo "==> tsan: no concurrency-labeled tests yet — skipping run"
  fi
fi

# GCC portability sweep (M1 "clang & gcc" gate support). Self-skips when no
# real g++ is present, so it is safe to always run; when a real GCC IS present
# it gates on clang-vs-gcc divergence. Non-substitute for Ubuntu gcc-13
# build+run (--docker, when a host exists).
if [[ $RUN_DOCKER == 0 ]]; then
  echo "==> gcc portability sweep"
  scripts/gcc-portability.sh
fi

echo "ci: OK"

#!/usr/bin/env bash
# ubuntu-portability.sh — full Linux gate battery (self-tuning.md §24).
#
# The macOS gates run the same three suites via presets; this script is the
# one-command AMD64 equivalent for a bare Ubuntu box (build-essential cmake
# ninja-build, optionally clang) or a linux/amd64 container. Preset names
# carry the historical "mac-" prefix but are compiler-agnostic.
#
# Usage (repo root):    ./scripts/ubuntu-portability.sh [--clang]
# Env:                  LLMP_TEST_SLACK (default 2 — loaded/shared machines)
#                       CXX/CC (honored when set; --clang pins clang++)
#
# Doctrine mirrors the macOS gates: plain → ASan+UBSan+FDBZ (halt_on_error +
# LeakSanitizer, both Linux-native) → TSan; grep output for sanitizer banners
# (a banner is a bug report, §19), never just the pass count.
set -euo pipefail
cd "$(dirname "$0")/.."

CXXARG=()
NAME="gcc"
if [[ "${1:-}" == "--clang" ]]; then
  CXXARG=(-DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang)
  NAME="clang"
  shift
fi
export LLMP_TEST_SLACK="${LLMP_TEST_SLACK:-2}"

configure() {
  local preset="$1"; shift
  local build_dir="$1"; shift
  if [[ ${#CXXARG[@]} -gt 0 ]] || [[ ! -f "$build_dir/CMakeCache.txt" ]]; then
    cmake --preset "$preset" "${CXXARG[@]}" >/dev/null
  fi
}

GATES=(
  "mac-debug:plain:Passed"
  "mac-debug-asan:asan:Failed"
  "mac-tsan:tsan:Failed"
)
for entry in "${GATES[@]}"; do
  preset="${entry%%:*}"; rest="${entry#*:}"; label="${rest%%:*}"
  echo "== [$NAME] $label ($preset) build"
  configure "$preset" "build/$preset"
  cmake --build --preset "$preset" -j "$(nproc)" 2>&1 \
    | grep -E "error:|warning:" | grep -v "ld: warning" | head -5 || true
  echo "== [$NAME] $label ctest (slack=$LLMP_TEST_SLACK)"
  if ! ctest --test-dir "build/$preset" -j 8 --output-on-failure 2>&1 \
       | tee "/tmp/llmp-${NAME}-${label}.log" \
       | grep -E "tests passed|tests failed" | head -2; then
    echo "GATE FAILED: $label ($NAME) — full log: /tmp/llmp-${NAME}-${label}.log"
    exit 1
  fi
  # Sanitizer banners in program output are BUG REPORTS (§19), not noise.
  if grep -qE "runtime error|ERROR: (Address|Thread)Sanitizer|SUMMARY: (Address|Thread)Sanitizer" \
       "/tmp/llmp-${NAME}-${label}.log"; then
    echo "SANITIZER BANNER in $label ($NAME) log — treat as a bug report (§19)."
    exit 1
  fi
done
echo "[$NAME] ALL LINUX GATES GREEN"

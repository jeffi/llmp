#!/usr/bin/env bash
# Local GCC portability sweep (supports the M1 "green on clang & gcc" gate).
# Ubuntu/gcc-13 CI is best-effort (no docker host yet, decision #19c), but a
# real GCC is present here via MacPorts, so we syntax-check every source, test,
# and public header with it to catch clang-vs-gcc divergence (two-phase lookup,
# template strictness, warning deltas) EARLY, before the codebase grows.
#
# -fsyntax-only: full parse + semantic analysis, no codegen/link, so MacPorts
# libstdc++ link quirks don't matter. Not a substitute for an Ubuntu gcc-13
# build+run; that stays scripts/ci.sh --docker's job when a host exists.
set -euo pipefail
cd "$(dirname "$0")/.."

GCC="${LLMP_GCC:-}"
if [[ -z "${GCC}" ]]; then
  for c in /opt/local/bin/g++-mp-15 /opt/local/bin/g++-mp-14 /opt/local/bin/g++-mp-13 \
           /opt/homebrew/bin/g++-15 /opt/homebrew/bin/g++-14 /opt/homebrew/bin/g++-13 \
           g++-15 g++-14 g++-13; do
    if command -v "${c}" >/dev/null 2>&1 && \
       ! "${c}" --version 2>/dev/null | grep -qi clang; then GCC="${c}"; break; fi
  done
fi
if [[ -z "${GCC}" ]]; then
  echo "gcc-portability: no real g++ found (Apple /usr/bin/g++ is a clang shim);"
  echo "                 set LLMP_GCC=/path/to/g++ to enable. Skipping."
  exit 0
fi
echo "gcc-portability: using ${GCC} ($(${GCC} --version | head -1))"

GEN="build/mac-debug-asan/generated"
INC=(-Isrc/util/include -Isrc/json/include -Isrc/status/include
     -Isrc/http/include -Isrc/core/include -Isrc/llamacpp/include
     -Isrc/perf/include -Isrc/proxy/include -Itestkit)
[[ -d "${GEN}" ]] && INC+=("-I${GEN}")
WARN=(-Wall -Wextra -Wshadow -Wconversion -Werror)

fail=0
checked=0
for f in src/*/src/*.cpp src/app/main.cpp tools/mockllama/main.cpp tests/*/test_*.cpp; do
  [[ -e "${f}" ]] || continue
  # skip module sources whose deps aren't implemented yet is unnecessary:
  # -fsyntax-only only needs headers, and all public headers are frozen.
  if ! "${GCC}" -std=c++20 "${WARN[@]}" "${INC[@]}" -fsyntax-only "${f}" 2>/tmp/gp.err; then
    echo "GCC FAIL: ${f}" >&2; sed 's/^/    /' /tmp/gp.err >&2; fail=1
  fi
  checked=$((checked + 1))
done
echo "gcc-portability: ${checked} translation unit(s) checked"
exit "${fail}"

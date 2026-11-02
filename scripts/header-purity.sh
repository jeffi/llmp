#!/usr/bin/env bash
# Header purity (00-infra §4): every public header must compile standalone.
# usage: header-purity.sh <compiler> <gen-include-dir> <include-dir>...
set -euo pipefail
cd "$(dirname "$0")/.."

CXX="${1:-c++}"; shift || true
INCS=()
for d in "$@"; do INCS+=("-I$d"); done
for dir in src/*/include; do INCS+=("-I${dir}"); done

# Xcode-shipped clang needs the SDK root explicitly when invoked bare (as
# CMake caches its absolute path). gcc / CommandLineTools clang / xcrun shim
# are unaffected — only add it when clang would otherwise miss the stdlib.
EXTRA=()
if "${CXX}" --version 2>/dev/null | grep -qi clang; then
  if ! printf '#include <atomic>\n#include <string>\nint main(){}\n' \
       | "${CXX}" -std=c++20 -fsyntax-only -x c++ - >/dev/null 2>&1; then
    sdk="$(xcrun --show-sdk-path 2>/dev/null || true)"
    [[ -n "${sdk}" ]] && EXTRA+=("-isysroot" "${sdk}")
  fi
fi

fail=0
count=0
for h in src/*/include/llmp/*/*.hpp; do
  [[ -e "$h" ]] || continue
  count=$((count + 1))
  if ! "${CXX}" -std=c++20 -Wall -Wextra -Wshadow -Wconversion \
       ${EXTRA[@]+"${EXTRA[@]}"} "${INCS[@]}" -fsyntax-only "$h" 2>&1; then
    echo "PURITY FAIL: ${h}" >&2
    fail=1
  fi
done
echo "header-purity: ${count} header(s) checked"
exit "${fail}"

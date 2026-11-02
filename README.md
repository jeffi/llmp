# llmp

Zero-dependency LLM proxy / gateway / load-balancer for heterogeneous
llama.cpp `llama-server` backends, with KV-cache-aware (prompt-prefix
affinity) routing. C++20, hand-written HTTP/JSON/CLI — no dependencies.

**Status: M0 (skeleton).** Public headers are frozen stubs; behavior lands
M1–M5 per the spec. Remote use is SSH-tunnel only (loopback bind default);
see `docs/spec/llmp/llmp-spec.md` §2.

## Build & test (macOS, Apple clang, CMake ≥ 3.25, ninja)

```sh
scripts/ci.sh                     # the gating CI run (Debug + ASan/UBSan)
# or manually:
cmake --preset mac-debug-asan
cmake --build --preset mac-debug-asan --parallel
ctest --test-dir build/mac-debug-asan --output-on-failure
```

Presets: `mac-debug` (no sanitizers), `mac-debug-asan` (CI default),
`mac-tsan` (concurrency suites via `scripts/ci.sh --tsan`), `mac-release`,
and `ubuntu-gcc-*`. Ubuntu is best-effort until a Linux host exists —
`scripts/ci.sh --docker` runs the gcc path in ubuntu:24.04, non-gating.

## Layout

- `docs/spec/` — frozen spec set (binding contract) + `llama-ref.txt`
- `src/<module>/include/llmp/<module>/` — frozen public headers; `src/<module>/src/` — impl
- `testkit/llmp/test/test.hpp` — home-grown single-header test harness
- `tools/mockllama/` — mock llama-server for scenario tests
- `scripts/` — `ci.sh`, `header-purity.sh` (topology/smoke scripts arrive at M5)

## License

MIT — see [LICENSE](LICENSE).

# Module 00 — Shared Infrastructure (build first)

Owner: single agent (or done before parallel work starts). Everything else depends
on this. Deliverable is a green-build skeleton: all module public headers present as
compilable stubs, empty test executables registered, CI script working.

## 1. Repository Layout

```
llmp/
├── CMakeLists.txt              # top-level; adds src/, tools/, tests/
├── CMakePresets.json           # mac-release, mac-debug-asan, ubuntu-gcc-release, ubuntu-gcc-debug-asan
├── cmake/
│   └── warnings.cmake          # shared warning flags, -Werror opt-in via CI only
├── specs/ -> (this plan dir copied in at repo init)
├── LICENSE          # MIT
├── docs/spec/       # frozen spec snapshot — binding for module agents
│                    # (drafted under ~/.opencode/plan; vendored at M0)
├── src/
│   ├── version.hpp.in   # CMake-configured version/build/compiler strings (§9)
│   ├── util/     include/llmp/util/*.hpp     src/*.cpp
│   ├── json/     include/llmp/json/*.hpp     src/*.cpp
│   ├── status/   include/llmp/status/*.hpp   src/*.cpp
│   ├── http/     include/llmp/http/*.hpp     src/*.cpp
│   ├── core/     include/llmp/core/*.hpp     src/*.cpp
│   ├── llamacpp/ include/llmp/llamacpp/*.hpp src/*.cpp
│   ├── perf/     include/llmp/perf/*.hpp     src/*.cpp
│   ├── proxy/    include/llmp/proxy/*.hpp    src/*.cpp
│   └── app/      main.cpp
├── testkit/
│   └── llmp/test/test.hpp      # home-grown test harness (header-only, no deps)
├── tools/
│   └── mockllama/              # mock llama-server (see app-integration spec)
├── tests/
│   ├── util/       test_util.cpp ...          # one exe per test source
│   ├── json/
│   ├── status/
│   ├── http/
│   ├── core/
│   ├── llamacpp/
│   ├── perf/
│   ├── proxy/
│   └── integration/            # scenario tests using mockllama
├── scripts/
│   ├── ci.sh                   # configure+build+ctest, both compilers if present
│   ├── topology-llama.sh       # real llama.cpp jaguar/taddy topology (M5)
│   ├── smoke-opencode.sh       # manual OpenCode acceptance (M5)
│   ├── tune-check.py           # offline reader for the --tune=measured audit
│   └── load-gen.py             # simulated load that fills that audit
└── README.md
```

### 1.1 Shared-seam manifest (threaded ↔ future poll/v2 variant)

These sources are designed to be **byte-shared** between the threaded build
and a future poll/reactor build of llmp (see `llmp-poll/` plan set and
llmp-spec decision log #17):

- **all of `src/json/`** — pure module, no I/O;
- **all of `src/util/`** — the poll variant may only ADD (superset), never
  change existing surfaces;
- **`status/` event-schema headers** (`<llmp/status/events.hpp>`) plus the
  console/JSONL golden files and the pinned `/stats` field list (§5.3) —
  additive-only contract;
- **`core/`** — the ticket-first admission kernel (llmp-spec §7.2): the
  blocking `acquire()` wrapper lives in its own TU (`router_wait.cpp`) that
  only the threaded build compiles;
- **`src/http/include/llmp/http/framing.hpp`** — request-line/header
  parse+serialize + chunked codec as pure byte-span functions, no sockets,
  standalone-compilable (http.md §2).

V2 (poll) reuses these verbatim; divergence outside the seam is the
migration surface. The **shared ticket-kernel suite runs unchanged in both
variants (fake clock); blocking-wrapper and transport tests are
threaded-only; the scenario/integration suite is a BEHAVIORAL contract run
against either binary.**

The rules governing what may be shared, and how components must be shaped to
stay shareable, are codified in **[component-doctrine.md](../component-doctrine.md)**
(this spec set's root): every module agent inherits it alongside its module
contract; "Violations fail review" applies to it as it does to the §10 graph.

## 2. CMake Requirements

- `cmake_minimum_required(VERSION 3.25)`; `project(llmp CXX)`; default `CMAKE_CXX_STANDARD 20`,
  required, no extensions (`CXX_EXTENSIONS OFF`).
- One static library target per module: `llmp_util`, `llmp_json`, `llmp_status`,
  `llmp_http`, `llmp_core`, `llmp_llamacpp`, `llmp_perf`, `llmp_proxy` with
  `target_link_libraries` exactly per the dependency graph in llmp-spec §10.
  Violations fail review.
- `llmp` executable from `src/app` (links all). `mockllama` tool executable.
- `enable_testing()`; every `tests/<mod>/test_*.cpp` becomes an executable linked
  against its module + `testkit` (INTERFACE target) and registered with `add_test`.
  Tests must run from any CWD and must not require network beyond loopback.
- Presets: Debug builds get `-fsanitize=address,undefined` (both toolchains
  support); Release gets `-O2`; **`-asan` is replaced by a separate `tsan`
  preset** (TSan is incompatible with ASan) used by `scripts/ci.sh --tsan` on
  the concurrency suites (llmp-spec §4.4 Verification). No other build-time
  feature switches — runtime behavior is CLI-only. (Sanitizer toggles are
  *local dev* conveniences, not supported configurations of the product.)
- Warnings baseline: `-Wall -Wextra -Wshadow -Wconversion` (relax per-file only with
  a comment). CI adds `-Werror`.
- Verify on: Apple clang 21 (arm64, MacPorts cmake/ninja present on this machine),
  and g++ ≥ 13 semantics (CI or Docker `ubuntu:24.04` for verification).

## 3. testkit — Home-grown Test Harness

Header-only, `llmp/test/test.hpp`, namespace `llmp::test`. No dependencies.

```cpp
// Auto-registration via static initializers; runner provided by TEST_MAIN().
#define TEST(name)            // registers fn; e.g. TEST(json_parse_roundtrip)
#define CHECK(expr)           // non-fatal continue-on-failure, prints file:line + values
#define CHECK_EQ(a, b)        // with <<values>> on failure (via to_string overloads)
#define REQUIRE(expr)         // fatal: aborts current test case (throw)
#define CHECK_TRUE / CHECK_FALSE / CHECK_CONTAINS(haystack, needle)
TEST_MAIN()                   // main(): runs all, prints per-case PASS/FAIL + summary,
                              // exit code = failed count; supports optional arg
                              // substring filter on test names.
```

- Each test case gets a fresh invocation; no ordering guarantees; no fixtures beyond
  RAII in the test body. Keep it ≤ ~250 lines total.
- Helper utilities allowed in testkit (not modules): `test::LoopbackPort()`
  (bind-0 then release), `test::TempDir`, `test::wait_until(pred, timeout)`,
  `test::latency(ms)` (LLMP_TEST_SLACK multiplier, §4).

## 4. Conventions

- **Timing-test slack:** any real-time latency assertion in tests must go
  through `test::latency(ms)` (testkit), which multiplies by the
  `LLMP_TEST_SLACK` env var (default 1; CI sets 4) — raw `< 20ms`-style
  assertions are prohibited (ASan/CI flakes). Applies to http/status/proxy
  latency assertions; fake-clock tests unaffected.

- Namespaces `llmp::util`, `llmp::json`, `llmp::http`, `llmp::core`,
  `llmp::llamacpp`, `llmp::perf`, `llmp::proxy`. Headers `<llmp/<mod>/<name>.hpp>`,
  `#pragma once`.
- Error style: in-band — `std::optional` for "maybe", small per-module
  `enum class XxxError` + `to_string()`, or `std::variant<T, Error>` where two
  outcomes dominate. No exceptions across module boundaries (http/json may use
  internally). No `assert()` for runtime validation (NDEBUG!).
- Threads/locks: `std::mutex`/`std::condition_variable`/`std::atomic` per the
  concurrency contract in llmp-spec §4.4 (lock inventory L1–L8, order L3→L4,
  leaf locks never nested; the ticket-wait L8 is caller-owned and never
  nests). **Any new lock or thread requires amending §4.4
  first** (review checklist). A `DEBUG_LOCK_ORDER` build flag enables
  held-set violation asserts for L3/L4 (test-only, off in release).
- Time: `using TimePoint = std::chrono::steady_clock::time_point;`
  `using Duration  = std::chrono::milliseconds;` in `<llmp/util/time.hpp>`.
  A `Duration` of `-1` is the INDEFINITE sentinel (helpers:
  `util::indefinite()`, `util::is_indefinite(d)`).
- Logging: only through `llmp::util` logger; modules take a module-name string.
- Every public header compiles standalone (`-include` purity check in CI: compile
  each header alone with `-fsyntax-only`).
- Templated header-only modules where appropriate (e.g. digest hash mixers,
  testkit, small string utilities); everything else header/impl split.

## 5. CI Script (`scripts/ci.sh`)

1. `cmake --preset <p>` + `cmake --build --parallel` + `ctest --output-on-failure`.
2. Runs default preset (clang, Debug+ASan/UBSan); with `--gcc` uses the gcc preset;
   with `--docker` runs the gcc path inside `ubuntu:24.04` (installs
   build-essential cmake ninja). **Posture (2026-11-01):** until a Linux host
   exists, Ubuntu is best-effort — the local macOS run *is* CI; the gcc/docker
   paths stay plumbable, findings are batched and fixed later.
3. With `--tsan`: builds the tsan preset and runs the concurrency suites
   (core/status/http + integration concurrency sweep) under a 10 s deadlock
   watchdog (llmp-spec §4.4 Verification).
4. Exit non-zero on any warning-as-error/test failure. Local runs skip `-Werror`.

## 6. Definition of Done (M0 gate)

- **Repo bootstrap is M0's first action:** `git init` (fresh history — nothing
  imported), MIT `LICENSE`, `.gitignore` (`build/`), vendored frozen spec
  under `docs/spec/` (+ `llama-ref.txt` placeholder), initial commit.
  Commit discipline: one commit per green module; annotated tags per
  milestone (M0…M5).
- Fresh clone → `scripts/ci.sh` green on Apple clang (gating); the Docker gcc
  path is best-effort and recorded, non-gating until a Linux host exists
  (§5 posture, 2026-11-01).
- All 7 module headers committed as stubs (bodies may be `throw std::logic_error`
  or return defaults — but signatures final and documented per module specs).
- `ctest` lists ~7 registered (trivial `pass`) test executables.
- README with build/run instructions.

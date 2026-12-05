# Module — util

Depends on: nothing (stdlib only). Consumed by every other module.
Deliverables: `<llmp/util/time.hpp>`, `log.hpp`, `str.hpp`, `hash.hpp`,
`options.hpp`, `argparse.hpp`, `ring.hpp`, `signal.hpp`.

## 1. Public API (frozen signatures)

### time.hpp
```cpp
using TimePoint = std::chrono::steady_clock::time_point;
using Duration  = std::chrono::milliseconds;
Duration indefinite();                    // sentinel: -1ms
bool     is_indefinite(Duration);
TimePoint now();                          // the only clock read; everywhere else time
                                          // is injected (testability)
std::string wall_clock_iso8601();         // for logs/stats output
```

### log.hpp
```cpp
enum class LogLevel { Error=0, Warn=1, Info=2, Debug=3, Trace=4 };
std::optional<LogLevel> parse_log_level(std::string_view);
void log_init(LogLevel, std::string_view file_path /*""=stderr*/, bool json);
// Thread-safe; level+timestamp+[module] on stderr; JSON mode = one object per line.
void log(LogLevel, std::string_view module, std::string_view msg);
// Convenience: LLMP_LOGINFO(mod, msg) macros capture level. Formatting at call
// site via std::format (C++20, available on both toolchains).
```

### str.hpp (small helpers only — resist a kitchen sink)
```cpp
std::string_view trim(std::string_view);
std::vector<std::string_view> split(std::string_view, char sep);
bool iequals(std::string_view, std::string_view);
bool starts_with_ic / ends_with_ic(...);
std::string to_lower(std::string_view);
std::string percent_decode(std::string_view);        // for backend URLs
bool parse_bool("1|0|true|false|yes|no");
bool parse_duration(std::string_view, Duration& out); // "120", "0.2", "1.5s",
                                         // "5m", "inf"; decimals in every form;
                                         // negative rejected except inf sentinel
bool parse_size   (std::string_view, uint64_t& out);  // "64M", "1024"
```

### hash.hpp (templated header-only)
```cpp
// Two independent 64-bit hashes over bytes; combined gives H2 (128-bit) used by
// the affinity checkpoint chain. Deterministic across compilers/platforms.
uint64_t hash_fnv1a_64(std::span<const std::byte>);
uint64_t hash_mix_64  (std::span<const std::byte>);  // wyhash-style mix
struct Hash2 { uint64_t a, b; /* ==, !=, std::hash specialization */ };
Hash2 hash2(std::span<const std::byte>);
```
**Algorithm pinning:** the golden vectors in `test_hash` *are* the normative
specification of `hash_mix_64` (the prose "wyhash-style" only describes intent).
The constants are committed before implementation and both toolchains must
reproduce them bit-exactly; changing the mixer requires regenerating the golden
vectors via an explicit, reviewed change (bindings/affinity are runtime-only, so
no cross-version persistence concern).

```cpp
// version.hpp — single source of the version constant:
//   #define LLMP_VERSION "0.1.0"  (+ build-type/compiler strings composed at
//   build time via CMake configure; --version prints per llmp-spec §9)
// rsrc.hpp:
bool ensure_fd_budget(int needed, int& out_limit);  // getrlimit/setrlimit raise
                                                    // toward hard limit; §8 fd
                                                    // budget; false if short
```

### options.hpp — the configuration data model (see llmp-spec §5.1)
Plain aggregates + enums exactly as specified in the master spec:
`BackendOpt`, `Options`, `BoundFullPolicy`, defaults, and
`std::string validate(const Options&)` (returns "" if OK: e.g. backends non-empty,
unique names, ports in range, speed > 0, slots ≥ 1).

### argparse.hpp
```cpp
// Hand-written parser for the full CLI surface (llmp-spec §9).
// Supports: --flag, --key value, --key=value, repeatable --backend,
// --help / --version output strings.
struct ParseResult { std::variant<util::Options, std::string /*error*/,
                                  int /*exit 0: help/version handled*/>; };
ParseResult parse_args(int argc, char** argv);
// Parses --backend NAME=URL[,slots=N][,speed=F][,model=M] with strict messages.
std::optional<BackendOpt> parse_backend_spec(std::string_view);
```
The CLI parser is the **only** writer of `Options` in v1 (the environment is read
*inside* `parse_args`, so this holds). Config precedence is
**default < environment < file (future) < CLI**: `parse_args` seeds from the base
`Options`, layers `LLMP_*` environment variables, then applies flags. Today the
only env var is `LLMP_API_KEY` (llmp-spec §9.1); a future `--config` file loader
will populate the same struct at the file layer (file hook point reserved:
`parse_args` takes an optional base `Options`).

### ring.hpp (templated header-only)
```cpp
template <class T, size_t N> class FixedRing;  // push_back overwrites oldest,
                                               // iterate oldest→newest; used for
                                               // RequestRecord buffers. No allocs.
```

### signal.hpp
```cpp
// install SIGINT/SIGTERM handlers setting an atomic flag + wakeup pipe fd;
// std::atomic<bool>& stop_requested(); int wakeup_fd();
```

## 2. Behavior Notes

- `parse_args` errors must be actionable one-liners including the offending token
  (agents/users paste these into shells). Usage errors → exit code 2.
- `--backend` URL must be `http://host:port` — reject `https://` with explicit
  "TLS not supported; use an ssh tunnel" message.
- Logger: no dynamic reconfiguration after `log_init`; safe before init (buffers
  nothing, drops with a stderr warning once).

## 3. Acceptance Tests (write BEFORE implementation)

`tests/util/`:
- `test_time`: indefinite sentinel round-trip; `parse_duration` "inf"/"0"/"10s"/
  "5m"/garbage.
- `test_str`: split/trim/percent-decode edge cases (empty fields, `%%25`, UTF-8
  bytes passthrough).
- `test_hash`: golden vectors (fixed strings → fixed H2 pairs — pinned constants
  so cross-compiler determinism is verified; run same test on gcc CI), empty input,
  1 MiB stability, distribution smoke (no duplicate in 10⁵ random buffers).
- `test_argparse`: every flag in llmp-spec §9; `--backend` full/missing/extra
  fields, duplicate names, bad URL schemes, comma-in-URL %-encoding, `--port 0`,
  port out of range, unknown flag, `--help` exit 0, missing `--backend` error.
- `test_options`: `validate()` catches each constraint listed in §5.1.
- `test_ring`: wrap order, overwrite-oldest, iteration order at partial/full.

## 4. Agent Brief

You own `src/util/` and `tests/util/` only. Public headers are frozen by the M0
stub; if you need a signature change, propose it before touching consumers. Do not
add third-party code. No exceptions across API boundaries. Target: compiles under
Apple clang 21 and g++ 13 with the shared warning flags, ASan-clean.

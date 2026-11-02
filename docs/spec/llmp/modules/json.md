# Module — json

Depends on: nothing (stdlib only). Consumed by core, proxy, llamacpp, mockllama.

## 1. Public API (frozen signatures) — `<llmp/json/json.hpp>`

```cpp
namespace llmp::json {

class Value {
 public:
  enum class Type { Null, Bool, Int, Double, String, Array, Object };
  // construction
  Value();                                   // Null
  Value(bool); Value(int64_t); Value(double); Value(std::string);
  static Value array(); static Value object();

  Type type() const;
  bool is_null/bool_/int_/number()/string/array/object() const;
  // access (checked; never UB): as_* return std::optional or defaults
  bool                as_bool  (bool def = false) const;
  int64_t             as_int   (int64_t def = 0) const;    // Int or integral Double
  double              as_double(double def = 0.0) const;
  std::string_view    as_string(std::string_view def = {}) const;
  // arrays
  size_t size() const;                        // array/object element count
  const Value& at(size_t i) const;            // Null sentinel if OOB
  // objects — insertion-ordered (dump preserves insertion order)
  bool has(std::string_view key) const;
  const Value& at(std::string_view key) const;// Null sentinel if missing
  Value& operator[](std::string_view key);    // creates (Object only)
  void erase(std::string_view key);
  // iteration
  const std::vector<std::pair<std::string, Value>>& items() const; // Object
  const std::vector<Value>& elems() const;                          // Array
};

struct ParseError { size_t offset; std::string message; };
// Strict RFC 8259. Rejects: trailing garbage, NaN/Infinity, bare CR, invalid
// UTF-8, nesting > 128. Duplicate object keys: KEPT-LAST with a debug log
// (deterministic, per §2).
std::variant<Value, ParseError> parse(std::string_view text);

// Serializer: compact, spec-escaped, valid UTF-8 enforced (invalid sequences
// replaced U+FFFD). ~2x std::string appends perf is fine at our sizes.
std::string dump(const Value&, bool pretty = false);

// ---- domain helpers (live here so core/proxy share them) ----
// Volatile (non-cache-affecting) request keys per llmp-spec §6.1:
bool is_volatile_key(std::string_view);            // "stream", "temperature", ...
// Canonical cache text per llmp-spec §6.1: blacklist semantics (everything not
// volatile and not llmp_*), key order = insertion order of the PARSED body
// (never sorted), per-message canon includes role/content/name/tool_calls/
// tool_call_id with the pinned 0x00–0x05 control separators, completions
// token-array joined per §6.1. Returns nullopt for: body not a JSON object;
// chat body without a `messages` array; completions body without `prompt`
// (proxy maps nullopt → HTTP 400, llmp-spec §6.1).
std::optional<std::string> canonical_prompt(const Value& request_body);
}
```

## 2. Behavior Notes

- **Parser is for inspection only.** llmp never reserializes a proxied request body;
  raw bytes are what get forwarded (llmp-spec §4.3). `canonical_prompt` implements
  llmp-spec **§6.1** exactly (blacklist keys, parse-order key sequence,
  `0x00`–`0x05` separators, message `name`/`tool_calls`/`tool_call_id`, the
  pinned completions join). The §6.1 text is normative; this module's golden
  tests encode it case-by-case.
- Duplicate object keys: keep last (RFC-permissive but deterministic).
- Numbers: integers with magnitude fitting int64 → `Int`; else `Double`. Round-trip
  `dump` of parsed doubles uses shortest-roundtrip (`std::format("{}", double)`).
- UTF-8 validated on parse (needed for hashing stability); escapes `\uXXXX` incl.
  surrogate pairs decoded.
- Performance target: ≥ 300 MB/s parse on typical chat bodies (hundreds of KB) —
  parse cost must stay far below network/inference time. Recursion depth ≤ 128.
- No exceptions thrown from `parse` on any input (fuzz requirement).

## 3. Acceptance Tests (BEFORE implementation)

`tests/json/`:
- `test_parse_scalars/values/arrays/objects`: RFC 8259 §2 golden suite, nested,
  unicode escapes, surrogate pairs, big/small numbers, `-0`, exponents.
- `test_parse_reject`: each rejection rule (trailing garbage, NaN, dup keys log,
  bad UTF-8 byte sequences, depth 129, unterminated, control chars in strings,
  bare CR/LF outside strings) → ParseError with correct offset ± 1.
- `test_dump`: roundtrip parse→dump→parse equality on corpus; escaping
  (`"`, `\`, control, DEL), pretty mode shape; insertion order preserved.
- `test_canonical_prompt`:
  - identical messages + different `temperature`/`stream`/`max_tokens` → same digest;
  - different system message → different; added tool → different; different
    `tool_choice` → different; assistant-prefix turn → different;
  - **tool_calls vs plain assistant message with identical content → different
    (no aliasing); `tool_call_id` difference → different; message `name`
    difference → different;**
  - **same body with two object keys swapped (inside a tool definition /
    content part) → different (parse-order rule is normative, pinned here);**
  - `prompt` completions string vs token array; token array [1,23] vs [12,3] →
    different (pinned `,` join); `input_prefix` difference → different;
  - multi-part content arrays;
  - unknown extra non-volatile keys → different (conservative);
  - `llmp_*` keys → ignored; `logit_bias`/`logprobs` → ignored;
  - chat body missing `messages` / completions missing `prompt` / top-level
    array → nullopt.
- `test_fuzz_smoke`: deterministic PRNG mutation of corpus (10⁵ parses) must not
  crash/leak under ASan (seed printed on failure).

## 4. Agent Brief

You own `src/json/` and `tests/json/`. This module is a leaf — no llmp includes.
Prioritize correctness (fuzz + RFC suite) over speed; optimize after tests are
green. Header-only is acceptable if you keep it clean; otherwise split.

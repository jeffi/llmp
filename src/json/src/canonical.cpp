#include <llmp/json/json.hpp>

namespace llmp::json {
namespace {

// llmp-spec §6.1, verbatim list: "{stream, max_tokens, max_completion_tokens,
// n, temperature, top_p, top_k, min_p, presence_penalty, frequency_penalty,
// seed, stop, user, logit_bias, logprobs, top_logprobs}" — pinned, never
// extend without amending the spec (component-doctrine #6).
constexpr std::string_view kVolatile[] = {
    "stream", "max_tokens", "max_completion_tokens", "n", "temperature",
    "top_p", "top_k", "min_p", "presence_penalty", "frequency_penalty",
    "seed", "stop", "user", "logit_bias", "logprobs", "top_logprobs"};

bool starts_with_llmp(std::string_view k) {
  return k.size() >= 5 && k.compare(0, 5, "llmp_") == 0;
}

// §6.1 completions: "input_prefix/input_suffix/suffix when present are
// appended after 0x05 separators (they render into the prompt)."
constexpr std::string_view kCompletionsSuffixKeys[] = {"input_prefix",
                                                       "input_suffix", "suffix"};

// String field as-is; other JSON types (including present-but-wrong types)
// degrade to their canonical JSON — deterministic, never throws.
void append_text(std::string& out, const Value& v) {
  if (v.is_string()) out += v.as_string();
  else out += dump(v);
}

// One top-level body field as canonical JSON of the single-pair object
// {"key": value}. §6.1 blacklist: "every other key — including unknown/future
// ones — affects the digest". Pair form is chosen over value-only ("the
// canonical JSON of any of tools, tool_choice, ...") so distinct keys with
// equal values cannot alias, and no separator outside the pinned 0x00–0x05
// set is invented. JSON's self-delimiting values make concatenation injective.
void append_field(std::string& out, std::string_view key, const Value& v) {
  out += dump(Value{std::string{key}});
  out += ':';
  out += dump(v);
}

// skip_volatile=false is used for the completions prompt object: the
// volatile list legislates request-body keys; inside prompt's multimodal
// form every remaining key renders, so all of them count (conservative).
void append_tail(std::string& out, const Value& body,
                 const std::vector<std::string_view>& skip,
                 bool skip_volatile = true) {
  for (const auto& kv : body.items()) {  // parse order, never sorted (§6.1)
    const std::string_view k = kv.first;
    if (skip_volatile && (is_volatile_key(k) || starts_with_llmp(k))) continue;
    bool dominated = false;
    for (auto s : skip)
      if (k == s) { dominated = true; break; }
    if (dominated) continue;
    out += '{';
    append_field(out, k, kv.second);
    out += '}';
  }
}

// §6.1 chat, per message: "role 0x00 content 0x01, where content is its
// canonical serialization (string as-is; parts array canonical JSON); then
// message name (if present) as name 0x02, and tool_calls / tool_call_id (if
// present) as their canonical JSON followed by 0x03 — tool-call turns change
// the rendered template and must not alias plain turns."
// Read: `name` is raw text (like content strings), tool_calls/tool_call_id
// are canonical JSON (a string tool_call_id keeps its JSON quotes), and each
// present field carries its own terminator, so a turn with both contributes
// "<tc>\x03<tci>\x03".
void append_message(std::string& out, const Value& m) {
  if (m.has("role")) append_text(out, m.at("role"));
  out += '\0';
  if (m.has("content")) append_text(out, m.at("content"));
  out += '\x01';
  if (m.has("name")) {
    append_text(out, m.at("name"));
    out += '\x02';
  }
  if (m.has("tool_calls")) { out += dump(m.at("tool_calls")); out += '\x03'; }
  if (m.has("tool_call_id")) { out += dump(m.at("tool_call_id")); out += '\x03'; }
}

// §6.1 completions prompt: "string as-is; a token array joined as decimal
// token ids with single ',' separators (pinned); mixed arrays per element
// (string raw, number decimal) with no separator; object form (prompt_string
// + multimodal) -> prompt_string then canonical-JSON of the multimodal
// references."
// Read: homogeneous-number arrays are the token-array case (`,`-joined);
// anything else is the mixed case — elements concatenated with NO separator
// (pinned asymmetry: [1,23] vs [12,3] differ, ["a",1] vs ["a1"] alias and the
// spec accepts that). Object form: prompt_string raw, then the remaining
// blacklisted keys as pair objects (multimodal refs, conservatively generic).
bool append_prompt(std::string& out, const Value& p) {
  if (p.is_string()) { out += p.as_string(); return true; }
  if (p.is_array()) {
    bool all_num = true;
    for (const auto& e : p.elems())
      if (!e.is_number()) { all_num = false; break; }
    if (all_num) {
      for (size_t i = 0; i < p.elems().size(); ++i) {
        if (i) out += ',';
        const Value& e = p.at(i);
        if (e.is_int()) out += std::to_string(e.as_int());
        else out += dump(e);  // decimal, shortest round-trip
      }
    } else {
      for (const auto& e : p.elems()) {
        if (e.is_string()) out += e.as_string();
        else out += dump(e);  // decimal for numbers, canonical JSON otherwise
      }
    }
    return true;
  }
  if (p.is_object()) {
    if (p.has("prompt_string")) append_text(out, p.at("prompt_string"));
    append_tail(out, p, {"prompt_string"}, /*skip_volatile=*/false);
    return true;
  }
  return false;  // Null/Bool/Int/Double prompt → digest failure (nullopt → 400)
}

}  // namespace

bool is_volatile_key(std::string_view key) {
  for (auto v : kVolatile)
    if (key == v) return true;
  return starts_with_llmp(key);  // §6.1: "plus any key starting with llmp_"
}

std::optional<std::string> canonical_prompt(const Value& request_body) {
  if (!request_body.is_object()) return std::nullopt;  // §6.1 digest failure

  std::string out;
  // Endpoint is inferred from shape (the module sees only the body): a
  // present `messages` key marks a chat body — and §6.1 makes a chat body
  // whose `messages` is not an array a digest failure, not a completions
  // fallback. Otherwise a present `prompt` marks a completions body.
  if (request_body.has("messages")) {
    const Value& msgs = request_body.at("messages");
    if (!msgs.is_array()) return std::nullopt;
    for (size_t i = 0; i < msgs.size(); ++i) {
      if (i) out += '\x04';  // "Messages are joined by 0x04."
      append_message(out, msgs.at(i));
    }
    // "Then, in body order, the canonical JSON of any of tools, tool_choice,
    // response_format, chat_template_kwargs, reasoning / reasoning_effort /
    // reasoning_budget that are present." Those named keys are ordinary
    // blacklisted members; the blacklist rule ("every other key — including
    // unknown/future ones — affects the digest") walks ALL non-volatile keys
    // in body order, which is what append_tail does.
    append_tail(out, request_body, {"messages"});
    return out;
  }
  if (request_body.has("prompt")) {
    if (!append_prompt(out, request_body.at("prompt"))) return std::nullopt;
    for (const auto& kv : request_body.items()) {
      for (auto s : kCompletionsSuffixKeys) {
        if (kv.first == s) { out += '\x05'; append_text(out, kv.second); break; }
      }
    }
    append_tail(out, request_body, {"prompt", "input_prefix", "input_suffix", "suffix"});
    return out;
  }
  return std::nullopt;  // neither endpoint shape → proxy maps to HTTP 400 (§6.1)
}

}  // namespace llmp::json

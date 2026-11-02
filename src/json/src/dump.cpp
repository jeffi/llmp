#include <llmp/json/json.hpp>

#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "utf8.hpp"

namespace llmp::json {
namespace {

void dump_string(std::string_view s, std::string& out) {
  out.push_back('"');
  size_t i = 0;
  const size_t n = s.size();
  while (i < n) {
    const unsigned char b = static_cast<unsigned char>(s[i]);
    if (b == '"') { out += "\\\""; ++i; continue; }
    if (b == '\\') { out += "\\\\"; ++i; continue; }
    if (b < 0x20) {
      switch (b) {
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: {
          static const char* kHex = "0123456789abcdef";
          out += "\\u00";
          out.push_back(kHex[(b >> 4) & 0xF]);
          out.push_back(kHex[b & 0xF]);
        }
      }
      ++i;
      continue;
    }
    if (b == 0x7F) { out += "\\u007f"; ++i; continue; }  // DEL escaped (json.md §3)
    if (b < 0x80) { out.push_back(static_cast<char>(b)); ++i; continue; }
    // Valid UTF-8 passes through; invalid sequences are replaced U+FFFD,
    // one per maximal subpart (json.md §1).
    const size_t len = utf8::seq_len(s, i);
    if (len == 0) {
      utf8::append_replacement(out);
      i += utf8::subpart_len(s, i);
      continue;
    }
    // seq_len()==1 covers ASCII handled above; multi-byte: copy verbatim.
    out.append(s, i, len);
    i += len;
  }
  out.push_back('"');
}

// Shortest representation that round-trips through strtod (json.md §2;
// <format> is banned, so probe %.*g precisions 1..17 — same digits as
// std::format("{}") for every value the parser can produce). Integral
// doubles keep ".0" so the VALUE distinction 2.0-vs-2 is visible in dump
// output; note the parser collapses integral-valued literals to Int
// (json.md §2 value interpretation), so re-parse yields Int either way —
// numerically equal spellings must produce equal canonical text (affinity).
void dump_double(double d, std::string& out) {
  if (!std::isfinite(d)) { out += "null"; return; }  // no JSON literal for NaN/inf
  char buf[64];
  for (int p = 1; p <= 17; ++p) {
    std::snprintf(buf, sizeof buf, "%.*g", p, d);
    if (std::strtod(buf, nullptr) == d) break;
  }
  out += buf;
  // Integral-valued Double (constructible, never parser-produced) keeps its
  // type through a re-parse: "1" would come back as Int.
  if (std::string_view{buf}.find_first_of(".e") == std::string_view::npos) out += ".0";
}

void dump_value(const Value& v, std::string& out, bool pretty, int depth) {
  switch (v.type()) {
    case Value::Type::Null: out += "null"; return;
    case Value::Type::Bool: out += v.as_bool() ? "true" : "false"; return;
    case Value::Type::Int: out += std::to_string(v.as_int()); return;
    case Value::Type::Double: dump_double(v.as_double(), out); return;
    case Value::Type::String: dump_string(v.as_string(), out); return;
    case Value::Type::Array: {
      if (v.elems().empty()) { out += "[]"; return; }
      out += '[';
      for (size_t i = 0; i < v.elems().size(); ++i) {
        if (i) out += ',';
        if (pretty) { out += '\n'; out.append(static_cast<size_t>(2 * (depth + 1)), ' '); }
        dump_value(v.at(i), out, pretty, depth + 1);
      }
      if (pretty) { out += '\n'; out.append(static_cast<size_t>(2 * depth), ' '); }
      out += ']';
      return;
    }
    case Value::Type::Object: {
      if (v.items().empty()) { out += "{}"; return; }
      out += '{';
      bool first = true;
      for (const auto& kv : v.items()) {  // insertion order — never sorted (json.md §1)
        if (!first) out += ',';
        first = false;
        if (pretty) { out += '\n'; out.append(static_cast<size_t>(2 * (depth + 1)), ' '); }
        dump_string(kv.first, out);
        out += ':';
        if (pretty) out += ' ';
        dump_value(kv.second, out, pretty, depth + 1);
      }
      if (pretty) { out += '\n'; out.append(static_cast<size_t>(2 * depth), ' '); }
      out += '}';
      return;
    }
  }
}

}  // namespace

std::string dump(const Value& v, bool pretty) {
  std::string out;
  dump_value(v, out, pretty, 0);
  return out;
}

}  // namespace llmp::json

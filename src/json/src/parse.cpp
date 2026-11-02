#include <llmp/json/json.hpp>

#include <cerrno>
#include <cmath>
#include <cstdlib>

#include "utf8.hpp"

namespace llmp::json {
namespace {

// Recursive-descent, no exceptions on any path (json.md §2 fuzz requirement).
// Recursion is bounded by the pinned depth limit before it can grow.
constexpr int kMaxDepth = 128;  // nesting > 128 rejected (json.md §2)

// The frozen public API exposes no array mutator (json.md §1), so the parser
// appends through a const_cast of elems(). Legal: the Value being filled is
// never a const object, and elems() aliases the real member vector.
std::vector<Value>& elems_mut(Value& v) {
  return const_cast<std::vector<Value>&>(v.elems());
}
std::vector<std::pair<std::string, Value>>& items_mut(Value& v) {
  return const_cast<std::vector<std::pair<std::string, Value>>&>(v.items());
}

class Parser {
 public:
  explicit Parser(std::string_view text) : t_(text) {}

  std::variant<Value, ParseError> run() {
    if (!skip_ws()) return err_;
    if (eof()) { fail(pos_, "empty input"); return err_; }
    Value v;
    if (!value(v, 0)) return err_;
    if (!skip_ws()) return err_;
    if (!eof()) { fail(pos_, "trailing garbage"); return err_; }
    return v;
  }

 private:
  std::string_view t_;
  size_t pos_ = 0;
  ParseError err_{0, ""};

  bool eof() const { return pos_ >= t_.size(); }
  char peek() const { return t_[pos_]; }

  bool fail(size_t offset, std::string msg) {
    err_ = ParseError{offset, std::move(msg)};
    return false;
  }

  // RFC 8259 ws is SP / HTAB / LF / CR — llmp rejects bare CR (json.md §1
  // header), so only the first three are whitespace here. LF stays legal:
  // pretty-printed bodies and test fixtures must parse.
  bool skip_ws() {
    for (;;) {
      if (eof()) return true;
      const char c = peek();
      if (c == ' ' || c == '\t' || c == '\n') { ++pos_; continue; }
      if (c == '\r') { fail(pos_, "bare CR outside string"); return false; }
      return true;
    }
  }

  bool literal(const char* lit, size_t len) {
    if (t_.substr(pos_, len) == std::string_view{lit, len}) { pos_ += len; return true; }
    return fail(pos_, "invalid literal");
  }

  bool value(Value& out, int depth) {
    if (eof()) return fail(pos_, "unexpected end of input");
    switch (peek()) {
      case '{': return object(out, depth);
      case '[': return array(out, depth);
      case '"': {
        std::string s;
        if (!string(s)) return false;
        out = Value{std::move(s)};
        return true;
      }
      case 't': if (!literal("true", 4)) return false; out = Value{true}; return true;
      case 'f': if (!literal("false", 5)) return false; out = Value{false}; return true;
      case 'n': if (!literal("null", 4)) return false; out = Value{}; return true;
      default: return number(out);
    }
  }

  bool object(Value& out, int depth) {
    if (depth + 1 > kMaxDepth) return fail(pos_, "nesting deeper than 128");
    ++pos_;  // '{'
    out = Value::object();
    if (!skip_ws()) return false;
    if (!eof() && peek() == '}') { ++pos_; return true; }
    for (;;) {
      if (!skip_ws()) return false;
      if (eof() || peek() != '"') return fail(pos_, "expected object key string");
      std::string key;
      if (!string(key)) return false;
      if (!skip_ws()) return false;
      if (eof() || peek() != ':') return fail(pos_, "expected ':'");
      ++pos_;
      if (!skip_ws()) return false;
      Value v;
      if (!value(v, depth + 1)) return false;
      // Duplicate keys: KEPT-LAST (json.md §2). Debug logging is not
      // possible inside this module (00-infra §1.1: src/json is I/O-free);
      // the deterministic keep-last is what downstream sees.
      bool dup = false;
      for (auto& kv : items_mut(out)) {
        if (kv.first == key) { kv.second = std::move(v); dup = true; break; }
      }
      if (!dup) out[key] = std::move(v);
      if (!skip_ws()) return false;
      if (eof()) return fail(pos_, "unterminated object");
      if (peek() == ',') { ++pos_; continue; }
      if (peek() == '}') { ++pos_; return true; }
      return fail(pos_, "expected ',' or '}'");
    }
  }

  bool array(Value& out, int depth) {
    if (depth + 1 > kMaxDepth) return fail(pos_, "nesting deeper than 128");
    ++pos_;  // '['
    out = Value::array();
    if (!skip_ws()) return false;
    if (!eof() && peek() == ']') { ++pos_; return true; }
    for (;;) {
      if (!skip_ws()) return false;
      Value v;
      if (!value(v, depth + 1)) return false;
      elems_mut(out).push_back(std::move(v));
      if (!skip_ws()) return false;
      if (eof()) return fail(pos_, "unterminated array");
      if (peek() == ',') { ++pos_; continue; }
      if (peek() == ']') { ++pos_; return true; }
      return fail(pos_, "expected ',' or ']'");
    }
  }

  static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  }

  bool hex4(uint32_t& out) {
    if (pos_ + 4 > t_.size()) return fail(t_.size(), "unterminated \\u escape");
    uint32_t cp = 0;
    for (int i = 0; i < 4; ++i) {
      const int d = hex_digit(t_[pos_]);
      if (d < 0) return fail(pos_, "invalid \\u escape");
      cp = (cp << 4) | static_cast<uint32_t>(d);
      ++pos_;
    }
    out = cp;
    return true;
  }

  bool string(std::string& out) {
    ++pos_;  // opening '"'
    for (;;) {
      if (eof()) return fail(pos_, "unterminated string");
      const unsigned char b = static_cast<unsigned char>(t_[pos_]);
      if (b == '"') { ++pos_; return true; }
      if (b == '\\') {
        ++pos_;
        if (eof()) return fail(pos_, "unterminated escape");
        const char e = t_[pos_++];
        switch (e) {
          case '"': out.push_back('"'); break;
          case '\\': out.push_back('\\'); break;
          case '/': out.push_back('/'); break;
          case 'b': out.push_back('\b'); break;
          case 'f': out.push_back('\f'); break;
          case 'n': out.push_back('\n'); break;
          case 'r': out.push_back('\r'); break;
          case 't': out.push_back('\t'); break;
          case 'u': {
            uint32_t cp = 0;
            if (!hex4(cp)) return false;
            if (cp >= 0xD800 && cp <= 0xDBFF) {  // high surrogate: pair required
              if (pos_ + 1 >= t_.size() || t_[pos_] != '\\' || t_[pos_ + 1] != 'u')
                return fail(pos_, "lone high surrogate escape");
              pos_ += 2;
              uint32_t lo = 0;
              if (!hex4(lo)) return false;
              if (lo < 0xDC00 || lo > 0xDFFF) return fail(pos_ - 4, "lone high surrogate escape");
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
              return fail(pos_ - 6, "lone low surrogate escape");
            }
            utf8::encode(out, cp);
            break;
          }
          default: return fail(pos_ - 1, "invalid escape");
        }
        continue;
      }
      if (b < 0x20) return fail(pos_, "control character in string");
      if (b >= 0x80) {
        const size_t len = utf8::seq_len(t_, pos_);
        if (len == 0) return fail(pos_, "invalid UTF-8 in string");
        out.append(t_, pos_, len);
        pos_ += len;
        continue;
      }
      out.push_back(static_cast<char>(b));
      ++pos_;
    }
  }

  bool number(Value& out) {
    const size_t start = pos_;
    if (!eof() && peek() == '-') ++pos_;
    if (eof()) return fail(start, "unterminated number");
    if (peek() == '0') {
      ++pos_;
    } else if (peek() >= '1' && peek() <= '9') {
      while (!eof() && peek() >= '0' && peek() <= '9') ++pos_;
    } else {
      return fail(pos_, "invalid number");  // also kills NaN/Infinity/+.5/.5
    }
    bool int_like = true;
    if (!eof() && peek() == '.') {
      int_like = false;
      ++pos_;
      if (eof() || peek() < '0' || peek() > '9') return fail(pos_, "invalid number");
      while (!eof() && peek() >= '0' && peek() <= '9') ++pos_;
    }
    if (!eof() && (peek() == 'e' || peek() == 'E')) {
      int_like = false;
      ++pos_;
      if (!eof() && (peek() == '+' || peek() == '-')) ++pos_;
      if (eof() || peek() < '0' || peek() > '9') return fail(pos_, "invalid number");
      while (!eof() && peek() >= '0' && peek() <= '9') ++pos_;
    }
    const std::string tok{t_, start, pos_ - start};
    // json.md §2: "integers with magnitude fitting int64 -> Int; else Double"
    // — integral *value*, so 1.0 and 1e2 are Int; 1.5 is Double.
    errno = 0;
    if (int_like) {
      const long long ll = std::strtoll(tok.c_str(), nullptr, 10);
      if (errno != ERANGE) { out = Value{static_cast<int64_t>(ll)}; return true; }
    }
    const double d = std::strtod(tok.c_str(), nullptr);
    if (std::isinf(d)) return fail(start, "number out of range");  // underflow allowed
    if (std::isfinite(d)) {
      double frac = 0.0;
      if (std::modf(d, &frac) == 0.0 && d >= -9223372036854775808.0 && d < 9223372036854775808.0) {
        out = Value{static_cast<int64_t>(d)};
        return true;
      }
    }
    out = Value{d};
    return true;
  }
};

}  // namespace

std::variant<Value, ParseError> parse(std::string_view text) {
  return Parser{text}.run();
}

}  // namespace llmp::json

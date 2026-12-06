#include <llmp/util/str.hpp>

#include <cstddef>
#include <limits>

namespace llmp::util {
namespace {

constexpr char lower_ascii(char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - ('A' - 'a')) : c;
}

bool is_ws(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

bool is_digit(char c) { return c >= '0' && c <= '9'; }

int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Powers of ten for decimal-fraction scaling in parse_duration (≤ 9 fraction
// digits are consumed; further digits are ignored, they are sub-nanosecond).
constexpr uint64_t pow10_u64(int n) {
  uint64_t p = 1;
  for (int i = 0; i < n; ++i) p *= 10;
  return p;
}

}  // namespace

std::string_view trim(std::string_view s) {
  size_t b = 0, e = s.size();
  while (b < e && is_ws(s[b])) ++b;
  while (e > b && is_ws(s[e - 1])) --e;
  return s.substr(b, e - b);
}

std::vector<std::string_view> split(std::string_view s, char sep) {
  // Empty input yields one empty field; adjacent separators yield empty fields
  // ("a,,b" -> {"a","","b"}) — the shape backend-spec parsing depends on.
  std::vector<std::string_view> out;
  size_t start = 0;
  while (true) {
    const size_t p = s.find(sep, start);
    if (p == std::string_view::npos) {
      out.push_back(s.substr(start));
      break;
    }
    out.push_back(s.substr(start, p - start));
    start = p + 1;
  }
  return out;
}

bool iequals(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (lower_ascii(a[i]) != lower_ascii(b[i])) return false;
  return true;
}

bool starts_with_ic(std::string_view s, std::string_view prefix) {
  if (prefix.size() > s.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i)
    if (lower_ascii(s[i]) != lower_ascii(prefix[i])) return false;
  return true;
}

bool ends_with_ic(std::string_view s, std::string_view suffix) {
  if (suffix.size() > s.size()) return false;
  const size_t off = s.size() - suffix.size();
  for (size_t i = 0; i < suffix.size(); ++i)
    if (lower_ascii(s[off + i]) != lower_ascii(suffix[i])) return false;
  return true;
}

std::string to_lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = lower_ascii(c);
  return out;
}

std::string percent_decode(std::string_view s) {
  // Invalid escapes pass through verbatim ("%zz", trailing "%a"); '+' is NOT
  // mapped to space (URL/path context, not form-encoding); non-ASCII bytes
  // pass through untouched (UTF-8 preserved).
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      const int hi = hex_val(s[i + 1]);
      const int lo = hex_val(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>(hi * 16 + lo));
        i += 2;
        continue;
      }
    }
    out.push_back(s[i]);
  }
  return out;
}

bool parse_bool(std::string_view s) {
  // No error channel in the signature: unrecognized spells false (util.md §1).
  const std::string_view t = trim(s);
  return iequals(t, "1") || iequals(t, "true") || iequals(t, "yes");
}

bool parse_duration(std::string_view s, Duration& out) {
  // Grammar (llmp-spec §9): "120" | "0.2" | "1.5s" | "5m" | "inf", with "h"
  // accepted as a courtesy unit. Bare number = seconds. No sign, no
  // exponent; decimals allowed in every form. Computed in integer decimal
  // arithmetic (round-half-up to ms) — no floating point, no platform drift.
  std::string_view t = trim(s);
  if (iequals(t, "inf")) {
    out = indefinite();
    return true;
  }
  if (t.empty()) return false;

  size_t i = 0;
  uint64_t ip = 0;  // integer part
  bool any_digit = false;
  for (; i < t.size() && is_digit(t[i]); ++i) {
    any_digit = true;
    if (ip > (std::numeric_limits<uint64_t>::max() - 9) / 10) return false;
    ip = ip * 10 + static_cast<uint64_t>(t[i] - '0');
  }
  uint64_t fp = 0;  // fractional digits as an integer
  int fdigits = 0;
  if (i < t.size() && t[i] == '.') {
    ++i;
    if (i >= t.size() || !is_digit(t[i])) return false;  // require a digit
    for (; i < t.size() && is_digit(t[i]); ++i) {
      if (fdigits < 9) {  // further digits are below ms resolution
        fp = fp * 10 + static_cast<uint64_t>(t[i] - '0');
        ++fdigits;
      }
    }
  }
  if (!any_digit) return false;

  uint64_t unit = 1000;  // default: seconds
  const std::string_view suffix = t.substr(i);
  if (suffix.empty() || iequals(suffix, "s")) {
    unit = 1000;
  } else if (iequals(suffix, "m")) {
    unit = 60'000;
  } else if (iequals(suffix, "h")) {
    unit = 3'600'000;
  } else {
    return false;
  }

  const uint64_t max_ms =
      static_cast<uint64_t>(std::numeric_limits<Duration::rep>::max());
  if (ip > max_ms / unit) return false;  // integer-part overflow
  uint64_t ms = ip * unit;
  if (fdigits > 0) {
    const uint64_t scale = pow10_u64(fdigits);
    const uint64_t add = (fp * unit + scale / 2) / scale;  // round half up
    if (ms > max_ms - add) return false;
    ms += add;
  }
  out = Duration(static_cast<Duration::rep>(ms));
  return true;
}

bool parse_size(std::string_view s, uint64_t& out) {
  // "1024", "64M" — binary multipliers (default max_body_bytes is 64 MiB, so
  // M means 1<<20). K/M/G accepted case-insensitively with optional trailing
  // 'B'. No sign, no decimals.
  const std::string_view t = trim(s);
  if (t.empty()) return false;
  size_t i = 0;
  uint64_t v = 0;
  bool any_digit = false;
  for (; i < t.size() && is_digit(t[i]); ++i) {
    any_digit = true;
    if (v > (std::numeric_limits<uint64_t>::max() - 9) / 10) return false;
    v = v * 10 + static_cast<uint64_t>(t[i] - '0');
  }
  if (!any_digit) return false;
  std::string_view suffix = t.substr(i);
  if (suffix.empty()) {
    out = v;
    return true;
  }
  if (suffix.size() == 2 && (suffix[1] == 'b' || suffix[1] == 'B'))
    suffix = suffix.substr(0, 1);
  uint64_t mult = 0;
  if (suffix.size() == 1) {
    switch (lower_ascii(suffix[0])) {
      case 'b': mult = 1; break;
      case 'k': mult = 1024ull; break;
      case 'm': mult = 1024ull * 1024; break;
      case 'g': mult = 1024ull * 1024 * 1024; break;
      default: return false;
    }
  } else {
    return false;
  }
  if (mult > 1 && v > std::numeric_limits<uint64_t>::max() / mult) return false;
  out = v * mult;
  return true;
}

bool constant_time_equal(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i)
    diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  return diff == 0;
}

}  // namespace llmp::util

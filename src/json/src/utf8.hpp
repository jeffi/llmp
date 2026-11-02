#pragma once
// Internal UTF-8 helpers for llmp::json (not a public header — lives under
// src/, included only by parse.cpp/dump.cpp; json.md §1: module is stdlib-only).
//
// parse.cpp uses utf8_seq_len() to REJECT invalid sequences (json.md §2:
// "UTF-8 validated on parse (needed for hashing stability)").
// dump.cpp uses utf8_seq_len()/append_replacement() to sanitize invalid
// sequences to U+FFFD (json.md §1: "valid UTF-8 enforced (invalid sequences
// replaced U+FFFD)"), following Unicode's maximal-subpart convention: one
// U+FFFD per ill-formed subsequence, never one per byte for truncated runs.

#include <cstdint>
#include <string>
#include <string_view>

namespace llmp::json::utf8 {

// Expected total byte length of the UTF-8 sequence starting at s[i], or 0 if
// the sequence is ill-formed (bad lead byte, bad continuation byte, overlong,
// surrogate encoding, or > U+10FFFF) or truncated before i+n.
// Bytes must be examined as unsigned (plain char is signed on x86).
inline size_t seq_len(std::string_view s, size_t i) {
  const unsigned char b0 = static_cast<unsigned char>(s[i]);
  const size_t n = s.size();
  if (b0 < 0x80) return 1;
  if (b0 < 0xC2 || b0 > 0xF4) return 0;  // C0/C1 overlong, F5+ out of range
  if (b0 < 0xE0) {                       // 2-byte
    if (i + 1 >= n) return 0;
    const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
    if (b1 < 0x80 || b1 > 0xBF) return 0;
    return 2;
  }
  if (b0 < 0xF0) {                       // 3-byte
    if (i + 2 >= n) return 0;
    const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
    // E0 must be followed by A0..BF (no overlong); ED must not encode a
    // surrogate (80..9F only).
    const unsigned char lo = (b0 == 0xE0) ? 0xA0 : 0x80;
    const unsigned char hi = (b0 == 0xED) ? 0x9F : 0xBF;
    if (b1 < lo || b1 > hi) return 0;
    const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
    if (b2 < 0x80 || b2 > 0xBF) return 0;
    return 3;
  }
  // 4-byte
  if (i + 3 >= n) return 0;
  const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
  const unsigned char lo = (b0 == 0xF0) ? 0x90 : 0x80;  // no overlong
  const unsigned char hi = (b0 == 0xF4) ? 0x8F : 0xBF;  // <= U+10FFFF
  if (b1 < lo || b1 > hi) return 0;
  const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
  const unsigned char b3 = static_cast<unsigned char>(s[i + 3]);
  if (b2 < 0x80 || b2 > 0xBF || b3 < 0x80 || b3 > 0xBF) return 0;
  return 4;
}

// Append one U+FFFD (EF BF BD) to out.
inline void append_replacement(std::string& out) {
  out.push_back(static_cast<char>(0xEF));
  out.push_back(static_cast<char>(0xBF));
  out.push_back(static_cast<char>(0xBD));
}

// Length in bytes of the MAXIMAL SUBPART (Unicode 3.9) starting at s[i> for an
// ill-formed sequence: the leading byte plus as many well-formed continuations
// as actually follow (a truncated run collapses to ONE replacement, not one
// per byte). Assumes seq_len(s, i) == 0 and i < s.size().
inline size_t subpart_len(std::string_view s, size_t i) {
  const unsigned char b0 = static_cast<unsigned char>(s[i]);
  size_t expect = 0;  // total bytes the lead byte starts
  if (b0 >= 0xC2 && b0 <= 0xDF) expect = 2;
  else if (b0 >= 0xE0 && b0 <= 0xEF) expect = 3;
  else if (b0 >= 0xF0 && b0 <= 0xF4) expect = 4;
  if (expect == 0) return 1;  // invalid lead: subpart is the lead byte
  // First continuation has range constraints (overlong/surrogate/range);
  // subsequent ones must be plain 80..BF.
  for (size_t k = 1; k < expect; ++k) {
    if (i + k >= s.size()) return k;  // truncated: what's present is the subpart
    const unsigned char b = static_cast<unsigned char>(s[i + k]);
    unsigned char lo = 0x80, hi = 0xBF;
    if (k == 1) {
      if (b0 == 0xE0) lo = 0xA0;
      else if (b0 == 0xED) hi = 0x9F;
      else if (b0 == 0xF0) lo = 0x90;
      else if (b0 == 0xF4) hi = 0x8F;
    }
    if (b < lo || b > hi) return k;  // ill-formed here: stop before b
  }
  return expect;  // seq was well-formed (caller said invalid — e.g. missing
                  // bytes beyond s — treat full width as subpart)
}

// Encode codepoint (already validated: < 0x10000, not a surrogate, or the
// scalar value of a valid surrogate pair) as UTF-8.
inline void encode(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

}  // namespace llmp::json::utf8

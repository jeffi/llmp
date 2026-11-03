// PromptDigest builder — llmp-spec §6.1/§6.2. Canonicalization itself is the
// json module's contract (json.md §2, blacklist keys, parse-order keys,
// 0x00–0x05 separators): make_digest DELEGATES to json::canonical_prompt so
// sampling-param changes never move the digest (volatile keys are covered
// there, §6.1). This TU is pure: no I/O, no clock.
#include <llmp/core/digest.hpp>

#include <array>
#include <cstddef>
#include <string_view>
#include <vector>

namespace llmp::core {

namespace {

std::span<const std::byte> as_bytes(const std::string& s) {
  return {reinterpret_cast<const std::byte*>(s.data()), s.size()};  // NOLINT
}

}  // namespace

// chain[i] = H2(canonical[0..(i+1)*B]) (llmp-spec §6.2). The full-text hash is
// NOT duplicated as a checkpoint: the final block boundary at or past the
// text's length IS `full` (re-storing it would alias and could break the
// deepest-hit depth ordering). Recorded interpretation (core.md §4).
// prefix_block == 0 degrades to a single `full` checkpoint (no zero modulo).
PromptDigest make_digest(const json::Value& body, size_t prefix_block) {
  PromptDigest d;
  const auto canonical = json::canonical_prompt(body);
  if (!canonical.has_value()) return d;  // invalid body (proxy 400s upstream,
                                         // llmp-spec §6.1); empty = "no digest"
  d.canonical = std::move(*canonical);
  d.full = util::hash2(as_bytes(d.canonical));
  if (prefix_block == 0) {
    d.chain.push_back(d.full);
    return d;
  }
  for (size_t end = prefix_block; end < d.canonical.size(); end += prefix_block)
    d.chain.push_back(util::hash2(as_bytes(d.canonical.substr(0, end))));
  d.chain.push_back(d.full);
  return d;
}

// Session identity is digest-derived, never client-declared (§6.4):
// "p" + lowercase-hex of full.a (16 nibbles).
std::string session_id_for_digest(const PromptDigest& d) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(17);
  out.push_back('p');
  std::array<char, 8> raw{};
  for (size_t i = 0; i < 8; ++i)
    raw[i] = static_cast<char>((d.full.a >> (8U * (7U - i))) & 0xFFU);
  for (const char c : raw) {
    const auto u = static_cast<unsigned char>(c);
    out.push_back(kHex[u >> 4U]);
    out.push_back(kHex[u & 0x0FU]);
  }
  return out;
}

}  // namespace llmp::core

// PromptDigest builder — llmp-spec §6.1/§6.2. Canonicalization itself is the
// json module's contract (json.md §2, blacklist keys, parse-order keys,
// 0x00–0x05 separators): make_digest DELEGATES to json::canonical_prompt so
// sampling-param changes never move the digest (volatile keys are covered
// there, §6.1). This TU is pure: no I/O, no clock.
#include <llmp/core/digest.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <string_view>
#include <vector>

namespace llmp::core {

namespace {

std::span<const std::byte> as_bytes(const std::string& s) {
  return {reinterpret_cast<const std::byte*>(s.data()), s.size()};  // NOLINT
}

std::span<const std::byte> as_bytes_prefix(const std::string& s, size_t end) {
  return {reinterpret_cast<const std::byte*>(s.data()), end};  // NOLINT
}

// Cost cap (decision #28): a fixed B-byte checkpoint over n-byte canonical
// text re-hashes ~n²/(2B) bytes — seconds per request on 100 KB+ agent
// prompts. Growing the block so the chain holds ≤ kMaxCheckpoints entries
// bounds total hashing at ~kMaxCheckpoints·n/2 regardless of size.
// B_eff = max(prefix_block, next_pow2(ceil(n / kMaxCheckpoints))):
//   • With the default B=1024 the rule is inert for n ≤ 64 KiB — every
//     fixture, golden vector and recorded digest stays byte-identical.
//   • Every emitted checkpoint stays H2(exact canonical prefix): power-of-two
//     growth nests boundaries, so chains from differently sized requests in
//     one conversation still share values at shared boundaries (affinity
//     resolve() matches on exact values only — core.md §2).
//   • prefix_block remains the floor: an explicit flag value is never
//     shrunk, only surpassed for oversized texts.
constexpr size_t kMaxCheckpoints = 64;

size_t effective_block(size_t prefix_block, size_t len) {
  const size_t need = (len + kMaxCheckpoints - 1) / kMaxCheckpoints;
  return std::max(prefix_block, std::bit_ceil(need));
}

}  // namespace

// chain[i] = H2(canonical[0..(i+1)*B_eff]) (llmp-spec §6.2 + cost cap,
// decision #28). The full-text hash is NOT duplicated as a checkpoint: the
// final block boundary at or past the text's length IS `full` (re-storing it
// would alias and could break the deepest-hit depth ordering). Recorded
// interpretation (core.md §4).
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
  const size_t block = effective_block(prefix_block, d.canonical.size());
  d.chain.reserve(d.canonical.size() / block + 2);
  for (size_t end = block; end < d.canonical.size(); end += block)
    d.chain.push_back(util::hash2(as_bytes_prefix(d.canonical, end)));
  d.chain.push_back(d.full);
  return d;
}

// M6d (llmp-spec §7.1 load tier, plan §15): the shared-prefix length behind
// a resolve hit, in bytes, for the CURRENT digest's chain. Chain values sit
// at exact multiples of the effective block (nested power-of-two growth,
// #28), so depth·B_eff is the shared length; the final chain entry IS `full`
// (digest.hpp NOTE), so a full-depth hit covers the whole canonical text.
size_t hit_bytes_for(const PromptDigest& d, size_t depth, size_t prefix_block) {
  if (depth == 0 || d.canonical.empty()) return 0;
  if (depth >= d.chain.size()) return d.canonical.size();
  const size_t bytes = depth * effective_block(prefix_block, d.canonical.size());
  return bytes < d.canonical.size() ? bytes : d.canonical.size();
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

#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>

namespace llmp::util {

// Two independent 64-bit hashes over bytes; combined gives H2 (128-bit) used by
// the affinity checkpoint chain. Deterministic across compilers/platforms:
// pure integer arithmetic, explicit little-endian byte assembly, no FP.
// Algorithm pinning: the golden vectors in test_hash ARE the normative spec of
// hash_mix_64 (util.md §1).
inline std::uint64_t hash_fnv1a_64(std::span<const std::byte> data) {
  std::uint64_t h = 14695981039346656037ULL;  // FNV-1a 64 offset basis
  for (const std::byte b : data) {
    h ^= static_cast<std::uint64_t>(static_cast<std::uint8_t>(b));
    h *= 1099511628211ULL;  // FNV prime
  }
  return h;
}

namespace hash_detail {

inline constexpr std::uint64_t kS0 = 0xa0761d6478bd642fULL;
inline constexpr std::uint64_t kS1 = 0xe7037ed1a0b428dbULL;
inline constexpr std::uint64_t kS2 = 0x8ebc6af09c88c6e3ULL;
inline constexpr std::uint64_t kS3 = 0x589965cc75374cc3ULL;

// 128-bit product folded by xor (wyhash's "wymum"). Exact integer arithmetic
// on both target toolchains (Apple clang 21, g++ ≥ 13 on arm64/x86-64).
inline std::uint64_t wymum(std::uint64_t a, std::uint64_t b) {
  const unsigned __int128 p = static_cast<unsigned __int128>(a) * b;
  return static_cast<std::uint64_t>(p) ^ static_cast<std::uint64_t>(p >> 64);
}

inline std::uint64_t le64(const std::uint8_t* p) {
  return static_cast<std::uint64_t>(p[0]) | (static_cast<std::uint64_t>(p[1]) << 8) |
         (static_cast<std::uint64_t>(p[2]) << 16) | (static_cast<std::uint64_t>(p[3]) << 24) |
         (static_cast<std::uint64_t>(p[4]) << 32) | (static_cast<std::uint64_t>(p[5]) << 40) |
         (static_cast<std::uint64_t>(p[6]) << 48) | (static_cast<std::uint64_t>(p[7]) << 56);
}

}  // namespace hash_detail

inline std::uint64_t hash_mix_64(std::span<const std::byte> data) {  // wyhash-style mix
  const auto* p = reinterpret_cast<const std::uint8_t*>(data.data());
  const std::size_t n = data.size();
  std::uint64_t h = hash_detail::kS3 ^ (static_cast<std::uint64_t>(n) * hash_detail::kS1);

  std::size_t i = 0;
  for (; n - i >= 16; i += 16) {
    h = hash_detail::wymum(h ^ hash_detail::le64(p + i),
                           hash_detail::kS2 ^ hash_detail::le64(p + i + 8));
    h = hash_detail::wymum(h ^ hash_detail::le64(p + i + 8),
                           hash_detail::kS1 ^ hash_detail::le64(p + i));
  }
  if (i < n) {  // zero-padded tail (< 16 bytes); length already mixed into h
    std::uint64_t t0 = 0, t1 = 0;
    for (std::size_t j = 0; i + j < n && j < 8; ++j)
      t0 |= static_cast<std::uint64_t>(p[i + j]) << (8u * j);
    for (std::size_t j = 8; i + j < n; ++j)
      t1 |= static_cast<std::uint64_t>(p[i + j]) << (8u * (j - 8));
    h = hash_detail::wymum(h ^ t0, hash_detail::kS2 ^ t1);
  }
  h = hash_detail::wymum(h ^ hash_detail::kS1, hash_detail::kS2);  // finalize
  h ^= h >> 29;
  h = hash_detail::wymum(h, hash_detail::kS3);
  return h ^ (h >> 32);
}

struct Hash2 {
  uint64_t a, b;
  bool operator==(const Hash2&) const = default;
  // != is the C++20 rewritten candidate of == (util.md §1: "==, !=").
};

inline Hash2 hash2(std::span<const std::byte> data) {
  return Hash2{hash_fnv1a_64(data), hash_mix_64(data)};
}

}  // namespace llmp::util

// std::hash specialization per util.md §1. NOTE(m0): combiner below is an
// M0 placeholder — only hash_mix_64's golden vectors are pinned, not this.
// M1: combiner kept as-is (not normative); it only distributes std::unordered_*
// buckets and never crosses the golden-vector contract.
template <>
struct std::hash<llmp::util::Hash2> {
  std::size_t operator()(const llmp::util::Hash2& h) const {
    return static_cast<std::size_t>(
        h.a ^ (h.b + 0x9e3779b97f4a7c15ULL + (h.a << 6) + (h.a >> 2)));
  }
};

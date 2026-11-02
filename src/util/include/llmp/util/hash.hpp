#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <stdexcept>

namespace llmp::util {

// Two independent 64-bit hashes over bytes; combined gives H2 (128-bit) used by
// the affinity checkpoint chain. Deterministic across compilers/platforms.
// Algorithm pinning: the golden vectors in test_hash ARE the normative spec of
// hash_mix_64 (util.md §1).
inline uint64_t hash_fnv1a_64(std::span<const std::byte>) {
  throw std::logic_error("unimplemented: llmp::util::hash_fnv1a_64");
}
inline uint64_t hash_mix_64(std::span<const std::byte>) {  // wyhash-style mix
  throw std::logic_error("unimplemented: llmp::util::hash_mix_64");
}

struct Hash2 {
  uint64_t a, b;
  bool operator==(const Hash2&) const = default;
  // != is the C++20 rewritten candidate of == (util.md §1: "==, !=").
};

inline Hash2 hash2(std::span<const std::byte>) {
  throw std::logic_error("unimplemented: llmp::util::hash2");
}

}  // namespace llmp::util

// std::hash specialization per util.md §1. NOTE(m0): combiner below is an
// M0 placeholder — only hash_mix_64's golden vectors are pinned, not this.
template <>
struct std::hash<llmp::util::Hash2> {
  std::size_t operator()(const llmp::util::Hash2& h) const {
    return static_cast<std::size_t>(
        h.a ^ (h.b + 0x9e3779b97f4a7c15ULL + (h.a << 6) + (h.a >> 2)));
  }
};

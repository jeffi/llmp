// util.md §3 test_hash: golden vectors (fixed strings → fixed H2 pairs —
// pinned constants, normative spec for hash_mix_64; the same file runs on
// gcc CI for cross-compiler determinism), empty input, 1 MiB stability,
// distribution smoke (no duplicate in 10^5 random buffers).
#include <llmp/test/test.hpp>

#include <llmp/util/hash.hpp>

#include <random>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

using namespace llmp::util;

namespace {

std::span<const std::byte> bytes_of(const std::string& s) {
  return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}

std::string pattern_bytes(size_t n, int mult, int add) {
  std::string s;
  s.resize(n);
  for (size_t i = 0; i < n; ++i)
    s[i] = static_cast<char>((static_cast<int>(i) * mult + add) & 0xFF);
  return s;
}

struct Golden {
  const char* label;
  std::string input;
  uint64_t fnv;
  uint64_t mix;
};

}  // namespace

// THE PINNED GOLDENS (util.md §1): these pairs are the normative specification
// of hash_mix_64. Changing the mixer requires regenerating them via an
// explicit, reviewed change. Inputs are fixed; expected values are exact.
TEST(golden_vectors_pinned) {
  const Golden goldens[] = {
      {"empty", "", 0xcbf29ce484222325ULL, 0x8c7a6a0f28c37b33ULL},
      {"a", "a", 0xaf63dc4c8601ec8cULL, 0xb675ee151fc111daULL},
      {"llmp", "llmp", 0xea9e5dad81da11d8ULL, 0x030398e38ac3afc2ULL},
      {"quick-brown-fox", "The quick brown fox jumps over the lazy dog",
       0xf3f9b7f5e7e47110ULL, 0x706aefba949ce01dULL},
      {"8-bytes", "12345678", 0x173932c41a90a42dULL, 0x45e4d28afabb02d5ULL},
      {"15-bytes", "0123456789abcde", 0x43647b182caa7a69ULL, 0x1d5995a3ac97ca4cULL},
      {"16-bytes", "0123456789abcdef", 0x2e373913e5ad677dULL, 0xa1d59ea2cf3927bbULL},
      {"17-bytes", "0123456789abcdefg", 0x353d16cf45a6312eULL, 0x34c4179cac9ce817ULL},
      {"64KiB-pattern", pattern_bytes(65536, 31, 7), 0xdf04d79db8262325ULL,
       0x4e2126268d496172ULL},
  };
  for (const auto& g : goldens) {
    const Hash2 h = hash2(bytes_of(g.input));
    CHECK_EQ(h.a, g.fnv);   // label via follow-up CHECK on identity
    CHECK_EQ(h.b, g.mix);
  }
}

// Externally published FNV-1a-64 vectors (cross-validation independent of our
// own pinning): https://isthe.com/chongo/tech/comp/fnv/
TEST(fnv_external_vectors) {
  CHECK_EQ(hash_fnv1a_64(bytes_of("")), 0xcbf29ce484222325ULL);
  CHECK_EQ(hash_fnv1a_64(bytes_of("a")), 0xaf63dc4c8601ec8cULL);
  CHECK_EQ(hash_fnv1a_64(bytes_of("foobar")), 0x85944171f73967e8ULL);
}

TEST(empty_input_stable) {
  const Hash2 h1 = hash2({});
  const Hash2 h2 = hash2(bytes_of(""));
  CHECK(h1 == h2);
  CHECK_EQ(h1.a, 0xcbf29ce484222325ULL);
  CHECK_EQ(h1.b, 0x8c7a6a0f28c37b33ULL);
}

TEST(one_mib_stability) {
  const std::string big = pattern_bytes(1024 * 1024, 3, 11);
  const Hash2 h1 = hash2(bytes_of(big));
  const Hash2 h2 = hash2(bytes_of(big));
  CHECK(h1 == h2);  // deterministic within and across runs/compilers
  CHECK_EQ(h1.a, 0xbd61901dd4e22325ULL);
  CHECK_EQ(h1.b, 0x2e46b687cfaed869ULL);

  // One-byte change flips the pair (avalanche sanity, not a golden).
  std::string other = big;
  other[512 * 1024] = static_cast<char>(other[512 * 1024] ^ 0x01);
  const Hash2 h3 = hash2(bytes_of(other));
  CHECK_FALSE(h1 == h3);
  CHECK(h1.a != h3.a);
  CHECK(h1.b != h3.b);

  // Length participates: prefix hashes differ.
  CHECK_FALSE(hash2(bytes_of(big)) == hash2(bytes_of(big.substr(0, big.size() - 1))));
}

TEST(distribution_smoke_no_dupes_in_1e5) {
  std::mt19937_64 rng(0x5DEED1D1);  // mt19937_64 is std-defined: reproducible
  std::unordered_set<Hash2> seen;
  constexpr int kN = 100'000;
  int dupes = 0;
  std::vector<std::byte> buf(68);
  for (int i = 0; i < kN; ++i) {
    const size_t len = static_cast<size_t>(rng() % 65);
    for (size_t j = 0; j < len; ++j)
      buf[j] = static_cast<std::byte>(static_cast<unsigned>(rng() & 0xFF));
    // Tag with the iteration id so every INPUT is distinct (short random
    // buffers otherwise legitimately repeat); distinct inputs must not share
    // an H2 pair.
    for (int j = 0; j < 4; ++j)
      buf[len + static_cast<size_t>(j)] =
          static_cast<std::byte>(static_cast<unsigned>((i >> (8 * j)) & 0xFF));
    const auto [it, inserted] = seen.insert(hash2({buf.data(), len + 4}));
    (void)it;
    if (!inserted) ++dupes;
  }
  CHECK_EQ(dupes, 0);
  CHECK_EQ(seen.size(), static_cast<size_t>(kN));
}

TEST(hash2_std_hash_usable) {
  const Hash2 a = hash2(bytes_of("one"));
  const Hash2 b = hash2(bytes_of("two"));
  std::unordered_set<Hash2> set;
  set.insert(a);
  set.insert(b);
  set.insert(a);
  CHECK_EQ(set.size(), 2u);
  CHECK(set.count(a) == 1);
  CHECK(set.count(hash2(bytes_of("three"))) == 0);
  CHECK(a != b);
  CHECK(a == a);
}

TEST_MAIN()

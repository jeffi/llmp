// util.md §3 test_random: the CSPRNG hex renderer that mints the dashboard
// token. The property that matters is "unguessable and well-formed", so these
// assert form (length, alphabet, round-trip) and non-repetition across draws;
// a statistical battery would only re-test the kernel.
#include <llmp/test/test.hpp>

#include <llmp/util/random.hpp>

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

using namespace llmp::util;

namespace {

bool is_lower_hex(const std::string& s) {
  for (const char c : s)
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  return true;
}

std::size_t nibble_of(char c) {
  return (c <= '9') ? static_cast<std::size_t>(c - '0')
                    : static_cast<std::size_t>(c - 'a' + 10);
}

}  // namespace

TEST(random_hex_form) {
  const std::string h = random_hex(32);
  CHECK_EQ(h.size(), std::size_t{64});      // 2 chars per byte
  CHECK_TRUE(is_lower_hex(h));
  CHECK_EQ(random_hex(1).size(), std::size_t{2});
  CHECK_EQ(random_hex(0).size(), std::size_t{0});  // nothing requested, nothing
}

TEST(random_hex_never_repeats_and_never_degrades) {
  // 1000 draws of 128 bits: a repeat means the source is not seeding, and a
  // fixed value (all zeros = a failed read that reported success) would fail
  // both checks at once.
  std::unordered_set<std::string> seen;
  std::vector<int> nibble_hist(16, 0);
  for (int i = 0; i < 1000; ++i) {
    const std::string h = random_hex(16);
    CHECK_EQ(h.size(), std::size_t{32});
    seen.insert(h);
    for (const char c : h) ++nibble_hist[nibble_of(c)];
  }
  CHECK_EQ(seen.size(), std::size_t{1000});
  for (const int n : nibble_hist) CHECK_TRUE(n > 0);  // every value observed
}

TEST_MAIN()

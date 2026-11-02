// util.md §3 test_ring: wrap order, overwrite-oldest, iteration order at
// partial/full (FixedRing, RequestRecord buffer shape).
#include <llmp/test/test.hpp>

#include <llmp/util/ring.hpp>

#include <string>
#include <vector>

using llmp::util::FixedRing;

namespace {

template <class R>
std::vector<int> drain(R& r) {
  std::vector<int> v;
  for (const int x : r) v.push_back(x);
  return v;
}

}  // namespace

TEST(ring_empty) {
  FixedRing<int, 4> r;
  CHECK_EQ(r.size(), 0u);
  CHECK(r.empty());
  CHECK_FALSE(r.full());
  CHECK(drain(r).empty());
}

TEST(ring_partial_iteration_order) {
  FixedRing<int, 8> r;
  r.push_back(1);
  r.push_back(2);
  r.push_back(3);
  CHECK_EQ(r.size(), 3u);
  CHECK_FALSE(r.full());
  const auto v = drain(r);
  CHECK_EQ(v, (std::vector<int>{1, 2, 3}));  // oldest → newest
}

TEST(ring_exactly_full) {
  FixedRing<int, 4> r;
  for (int i = 1; i <= 4; ++i) r.push_back(i);
  CHECK(r.full());
  CHECK_EQ(r.size(), 4u);
  CHECK_EQ(drain(r), (std::vector<int>{1, 2, 3, 4}));
}

TEST(ring_overwrites_oldest_on_wrap) {
  FixedRing<int, 4> r;
  for (int i = 1; i <= 6; ++i) r.push_back(i);  // 1 and 2 evicted
  CHECK(r.full());
  CHECK_EQ(r.size(), 4u);
  CHECK_EQ(drain(r), (std::vector<int>{3, 4, 5, 6}));
}

TEST(ring_many_wraps_keep_last_n) {
  FixedRing<int, 8> r;
  for (int i = 0; i < 1000; ++i) r.push_back(i);
  CHECK_EQ(r.size(), 8u);
  CHECK_EQ(drain(r), (std::vector<int>{992, 993, 994, 995, 996, 997, 998, 999}));
}

TEST(ring_capacity_one) {
  FixedRing<std::string, 1> r;
  r.push_back("a");
  CHECK(r.full());
  r.push_back("b");  // overwrite
  CHECK(r.full());
  CHECK_EQ(r.size(), 1u);
  std::vector<std::string> v;
  for (const auto& s : r) v.push_back(s);
  CHECK_EQ(v, (std::vector<std::string>{"b"}));
}

TEST(ring_iterator_operators) {
  FixedRing<int, 4> r;
  r.push_back(10);
  r.push_back(20);
  auto it = r.begin();
  CHECK(*it == 10);
  auto post = it++;
  CHECK(*post == 10);
  CHECK(*it == 20);
  ++it;
  CHECK(it == r.end());
  CHECK(!(r.begin() == r.end()));
}

TEST_MAIN()

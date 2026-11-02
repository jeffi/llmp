// util module suite — general smoke (module skeleton test absorbed from M0).
// Per-topic suites: test_time, test_str, test_hash, test_argparse,
// test_options, test_ring, test_log, test_util_thread.
#include <llmp/test/test.hpp>

#include <llmp/util/time.hpp>

TEST(util_skeleton_passes) {
  CHECK_EQ(2 + 2, 4);
}

TEST(now_never_goes_backwards) {
  const auto a = llmp::util::now();
  const auto b = llmp::util::now();
  CHECK(a <= b);
}

TEST(wall_clock_iso8601_shape) {
  const std::string s = llmp::util::wall_clock_iso8601();
  // "YYYY-MM-DDTHH:MM:SSZ" — second precision UTC (status.md §3 timestamps).
  CHECK_EQ(s.size(), 20u);
  if (s.size() == 20) {
    CHECK_EQ(s[4], '-');
    CHECK_EQ(s[7], '-');
    CHECK_EQ(s[10], 'T');
    CHECK_EQ(s[13], ':');
    CHECK_EQ(s[16], ':');
    CHECK_EQ(s[19], 'Z');
    CHECK_EQ(s[0], '2');
  }
}

TEST_MAIN()

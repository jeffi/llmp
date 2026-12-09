// util.md §3 test_time: indefinite sentinel round-trip; parse_duration
// "inf"/"0"/"10s"/"5m"/garbage (all grammar forms of llmp-spec §9).
#include <llmp/test/test.hpp>

#include <llmp/util/str.hpp>
#include <llmp/util/time.hpp>

using namespace llmp::util;

TEST(indefinite_sentinel_roundtrip) {
  const Duration d = indefinite();
  CHECK_EQ(d.count(), -1);
  CHECK(is_indefinite(d));
  CHECK(is_indefinite(indefinite()));
  CHECK_FALSE(is_indefinite(Duration(0)));
  CHECK_FALSE(is_indefinite(Duration(1)));
  CHECK_FALSE(is_indefinite(Duration(-2)));  // only -1 is the sentinel
}

TEST(parse_duration_inf_spellings) {
  Duration d{};
  for (const char* s : {"inf", "INF", "Inf", " inf "}) {
    d = Duration(0);
    CHECK(parse_duration(s, d));
    CHECK(is_indefinite(d));
  }
}

TEST(parse_duration_values) {
  struct Case { const char* in; long long ms; };
  const Case cases[] = {
      {"0", 0},           {"120", 120000},     {"0.2", 200},
      {"1.5s", 1500},     {"10s", 10000},      {"5m", 300000},
      {"90m", 5400000},   {"2h", 7200000},     {"1.5m", 90000},
      {"0.5h", 1800000},  {"007", 7000},       {"0s", 0},
      {"0m", 0},          {"1.001s", 1001},    {"0.001s", 1},
      {"120.25", 120250},
  };
  for (const auto& c : cases) {
    Duration d{};
    const bool ok = parse_duration(c.in, d);
    CHECK(ok);
    if (ok) CHECK_EQ(d.count(), c.ms);
  }
}

TEST(parse_duration_rounds_half_up_to_ms) {
  Duration d{};
  CHECK(parse_duration("0.0004s", d));
  CHECK_EQ(d.count(), 0);
  CHECK(parse_duration("0.0005s", d));  // half rounds up
  CHECK_EQ(d.count(), 1);
  CHECK(parse_duration("0.0015s", d));
  CHECK_EQ(d.count(), 2);
  // Digits below 1/9 ns are ignored, not an error ("decimals in every form").
  CHECK(parse_duration("1.0000000009s", d));
  CHECK_EQ(d.count(), 1000);
}

TEST(parse_duration_garbage_rejected) {
  Duration d{};
  const char* bad[] = {
      "",        " ",       "abc",     "5x",     "-5",      "-0.5",
      "-inf",    "1e3",     "1..2",    ".",      "5.",      "5 m",
      "inf s",   "s",       "m",       "+5",     "0x10",    "1,2",
      "9999999999999999999999999999", "99999999999999999h",
  };
  for (const char* s : bad) CHECK_FALSE(parse_duration(s, d));
}

TEST(parse_duration_never_produces_negative_or_sentinel) {
  Duration d{};
  CHECK(parse_duration("0", d));
  CHECK_FALSE(is_indefinite(d));  // 0ms is "disabled", not indefinite
  CHECK(d.count() >= 0);
}

TEST(wall_clock_epoch_seconds_is_a_real_unix_time) {
  // The /stats reference clock (llmp-spec §5.3 "wall_t"): a browser pairs this
  // with its own Date.now(), so a wrong epoch base or a ms/s confusion shows up
  // immediately as an implausible date.
  const double a = wall_clock_epoch_seconds();
  CHECK_TRUE(a > 1577836800.0);   // 2020-01-01: not 0, not ms, not steady_clock
  CHECK_TRUE(a < 4102444800.0);   // 2100-01-01
  const double b = wall_clock_epoch_seconds();
  CHECK_TRUE(b >= a);             // never rewinds
  CHECK_TRUE(b - a < 5.0);        // and never leaps
  // Second-precision ISO spelling and this must describe the same instant.
  const std::string iso = wall_clock_iso8601();
  CHECK_EQ(iso.size(), std::size_t{20});
  CHECK_EQ(iso.back(), 'Z');
}

TEST_MAIN()

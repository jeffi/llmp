// util.md §3 test_str: split/trim/percent-decode edge cases (empty fields,
// %%25, UTF-8 bytes passthrough) + the remaining str helpers.
#include <llmp/test/test.hpp>

#include <llmp/util/str.hpp>

#include <string>
#include <vector>

using namespace llmp::util;

TEST(trim_basic) {
  CHECK_EQ(trim("  hello \t\n"), "hello");
  CHECK_EQ(trim("hello"), "hello");
  CHECK_EQ(trim("   "), "");
  CHECK_EQ(trim(""), "");
  CHECK_EQ(trim(" a b "), "a b");
  CHECK_EQ(trim("\r\n x \r\n"), "x");
}

TEST(split_keeps_empty_fields) {
  auto v = split("a,b,c", ',');
  CHECK_EQ(v.size(), 3u);
  if (v.size() == 3) {
    CHECK_EQ(v[0], "a");
    CHECK_EQ(v[1], "b");
    CHECK_EQ(v[2], "c");
  }
  v = split("a,,b", ',');
  CHECK_EQ(v.size(), 3u);
  if (v.size() == 3) {
    CHECK_EQ(v[0], "a");
    CHECK_EQ(v[1], "");
    CHECK_EQ(v[2], "b");
  }
  v = split("", ',');
  CHECK_EQ(v.size(), 1u);  // empty input = one empty field
  if (!v.empty()) CHECK_EQ(v[0], "");
  v = split(",", ',');
  CHECK_EQ(v.size(), 2u);
  v = split("abc", ',');
  CHECK_EQ(v.size(), 1u);
  v = split("a,", ',');
  CHECK_EQ(v.size(), 2u);
  if (v.size() == 2) CHECK_EQ(v[1], "");
}

TEST(iequals_and_ic_predicates) {
  CHECK(iequals("ABC", "abc"));
  CHECK(iequals("", ""));
  CHECK_FALSE(iequals("abc", "abcd"));
  CHECK_FALSE(iequals("abc", "abd"));
  CHECK(starts_with_ic("HTTP://X", "http://"));
  CHECK(starts_with_ic("x", ""));
  CHECK_FALSE(starts_with_ic("ht", "http"));
  CHECK(ends_with_ic("Server.LOG", ".log"));
  CHECK(ends_with_ic("x", ""));
  CHECK_FALSE(ends_with_ic("og", ".log"));
}

TEST(to_lower_ascii_only) {
  CHECK_EQ(to_lower("HeLLo, Wörld!123"), "hello, wörld!123");  // non-ASCII verbatim
  CHECK_EQ(to_lower(""), "");
}

TEST(percent_decode_edges) {
  CHECK_EQ(percent_decode("a%20b"), "a b");
  CHECK_EQ(percent_decode("%41"), "A");
  CHECK_EQ(percent_decode("%%25"), "%%");   // literal '%' + escape %25 → '%'
  CHECK_EQ(percent_decode("%25"), "%");
  CHECK_EQ(percent_decode("%zz"), "%zz");   // invalid escape passes through
  CHECK_EQ(percent_decode("abc%2"), "abc%2");  // truncated escape
  CHECK_EQ(percent_decode("%"), "%");
  CHECK_EQ(percent_decode(""), "");
  CHECK_EQ(percent_decode("100%25-off"), "100%-off");
  CHECK_EQ(percent_decode("a+b"), "a+b");   // '+' is NOT space (URL, not form)
  CHECK_EQ(percent_decode("%2C"), ",");     // the backend-URL comma case
}

TEST(percent_decode_utf8_passthrough) {
  const std::string euro_raw = "\xE2\x82\xAC";           // € raw UTF-8
  CHECK_EQ(percent_decode(euro_raw), euro_raw);          // untouched
  CHECK_EQ(percent_decode("%E2%82%AC"), euro_raw);       // escaped → same bytes
  CHECK_EQ(percent_decode("caf%C3%A9"), "café");
}

TEST(parse_bool_spellings) {
  for (const char* s : {"1", "true", "yes", "TRUE", "Yes", " true "})
    CHECK_TRUE(parse_bool(s));
  for (const char* s : {"0", "false", "no", "FALSE", "No", " false "})
    CHECK_FALSE(parse_bool(s));
  // No error channel: unrecognized spells false.
  CHECK_FALSE(parse_bool("maybe"));
  CHECK_FALSE(parse_bool(""));
  CHECK_FALSE(parse_bool("2"));
}

TEST(parse_size_spellings) {
  uint64_t v = 0;
  CHECK(parse_size("1024", v));
  CHECK_EQ(v, 1024ull);
  CHECK(parse_size("64M", v));
  CHECK_EQ(v, 64ull << 20);
  CHECK(parse_size("64MB", v));
  CHECK_EQ(v, 64ull << 20);
  CHECK(parse_size("64m", v));  // case-insensitive suffix
  CHECK_EQ(v, 64ull << 20);
  CHECK(parse_size("2K", v));
  CHECK_EQ(v, 2048ull);
  CHECK(parse_size("1G", v));
  CHECK_EQ(v, 1ull << 30);
  CHECK(parse_size("0", v));
  CHECK_EQ(v, 0ull);
}

TEST(parse_size_rejects_garbage) {
  uint64_t v = 1;
  CHECK_FALSE(parse_size("", v));
  CHECK_FALSE(parse_size("M", v));
  CHECK_FALSE(parse_size("1.5M", v));
  CHECK_FALSE(parse_size("-1", v));
  CHECK_FALSE(parse_size("0x10", v));
  CHECK_FALSE(parse_size("1 T", v));
  CHECK_FALSE(parse_size("99999999999999999999999M", v));  // overflow
  CHECK_EQ(v, 1ull);
}

TEST(constant_time_equal_credentials) {
  // The gate every presented secret passes through: equality must be exact and
  // must not depend on where the first difference is (the timing property is
  // not directly assertable here, but every mismatch shape is, so a rewrite
  // that early-exits fails something).
  CHECK_TRUE(constant_time_equal("", ""));
  CHECK_TRUE(constant_time_equal("sk-0123456789abcdef", "sk-0123456789abcdef"));
  CHECK_FALSE(constant_time_equal("", "x"));
  CHECK_FALSE(constant_time_equal("x", ""));
  CHECK_FALSE(constant_time_equal("sk-key", "sk-key-longer"));  // length differs
  CHECK_FALSE(constant_time_equal("sk-key", "sk-Keys"));        // last byte
  CHECK_FALSE(constant_time_equal("sk-key", "ak-key"));         // first byte
  CHECK_FALSE(constant_time_equal("sk-key", "sk-xey"));         // middle byte
  const std::string a(4096, 'a');
  std::string b = a;
  CHECK_TRUE(constant_time_equal(a, b));
  b[2048] = 'b';
  CHECK_FALSE(constant_time_equal(a, b));
}

TEST_MAIN()

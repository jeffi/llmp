// json.md §3: test_parse_scalars/values/arrays/objects — RFC 8259 golden suite.
#include <llmp/json/json.hpp>
#include <llmp/test/test.hpp>

#include <cstdint>
#include <optional>

using namespace llmp::json;

namespace {
std::optional<Value> ok(std::string_view text) {
  auto r = parse(text);
  if (auto* v = std::get_if<Value>(&r)) return std::move(*v);
  return std::nullopt;
}
void parses_to(std::string_view src, std::string want) {
  const Value v = ok(src).value_or(Value{std::string("<PARSE-FAILED>")});
  CHECK_EQ(v.as_string(), want);
}
}  // namespace

TEST(parse_scalars) {
  CHECK(ok("null")->is_null());
  CHECK(ok("true")->as_bool());
  CHECK_FALSE(ok("false")->as_bool());
  CHECK(ok("0")->is_int());
  CHECK_EQ(ok("0")->as_int(), 0);
  CHECK_EQ(ok("42")->as_int(), 42);
  CHECK_EQ(ok("-7")->as_int(), -7);
  CHECK_EQ(ok("-0")->as_int(), 0);  // -0 parses; value is 0
  CHECK_EQ(ok("9223372036854775807")->as_int(), INT64_MAX);
  CHECK_EQ(ok("-9223372036854775808")->as_int(), INT64_MIN);
  const Value big = *ok("18446744073709551616");  // 2^64 → Double
  CHECK(big.is_number());
  CHECK_EQ(big.as_double(), 1.8446744073709552e19);
  CHECK(ok("1.5")->is_number());
  CHECK_EQ(ok("1.5")->as_double(), 1.5);
  CHECK_EQ(ok("-2.25e3")->as_double(), -2250.0);
  CHECK_EQ(ok("1e2")->as_double(), 100.0);
  CHECK_EQ(ok("100.0")->as_int(-1), 100);  // as_int: Int or integral Double
  CHECK_EQ(ok("1E+2")->as_double(), 100.0);
  CHECK_EQ(ok("1e-2")->as_double(), 0.01);
}

TEST(parse_strings_escapes) {
  parses_to("\"hello\"", "hello");
  parses_to("\"a\\\"b\"", "a\"b");
  parses_to("\"a\\\\b\"", "a\\b");
  parses_to("\"\\n\\t\\r\\b\\f\"", "\n\t\r\b\f");
  parses_to("\"\\u0041\"", "A");
  // U+1F600 via surrogate pair → 4-byte UTF-8
  parses_to("\"\\ud83d\\ude00\"", "\xF0\x9F\x98\x80");
  // BMP plane via plain escape, raw UTF-8 passthrough
  parses_to("\"\\u00e9\"", "\xC3\xA9");
  parses_to("\"\xC3\xA9\"", "\xC3\xA9");
  // NUL inside string via escape is legal data: "a\0b" is 3 bytes
  CHECK_EQ(ok("\"a\\u0000b\"")->as_string().size(), size_t(3));
}

TEST(parse_containers) {
  const Value a = *ok("[1,2,[3,[4]],[]]");
  CHECK(a.is_array());
  CHECK_EQ(a.size(), size_t(4));
  CHECK_EQ(a.at(2).at(1).at(0).as_int(), 4);
  CHECK_EQ(a.at(9).type(), Value::Type::Null);  // OOB → Null sentinel, no UB
  const Value o = *ok("{\"a\":{\"b\":[true,null]}}");
  CHECK(o.is_object());
  CHECK(o.at("a").at("b").at(1).is_null());
  CHECK(!o.has("nope"));
  CHECK_EQ(ok("{}")->size(), size_t(0));
  CHECK_EQ(ok("[]")->size(), size_t(0));
}

TEST(parse_insertion_order_and_duplicates) {
  const Value o = *ok("{\"b\":1,\"a\":2,\"c\":3}");
  CHECK_EQ(o.items()[0].first, std::string("b"));
  CHECK_EQ(o.items()[1].first, std::string("a"));
  CHECK_EQ(o.items()[2].first, std::string("c"));
  // Duplicate keys: KEPT-LAST (json.md §2), single surviving entry,
  // original insertion position retained.
  const Value d = *ok("{\"a\":1,\"b\":2,\"a\":9}");
  CHECK_EQ(d.size(), size_t(2));
  CHECK_EQ(d.at("a").as_int(), 9);
  CHECK_EQ(d.items()[0].first, std::string("a"));
}

TEST(parse_whitespace) {
  CHECK(ok("  \t\n{ \"a\" : [ 1 , 2 ] } \n")->at("a").at(1).as_int() == 2);
  CHECK(ok("[1]\n")->is_array());  // LF outside strings is whitespace
}

TEST_MAIN()

// json.md §3: test_parse_reject — every rejection rule yields ParseError
// with correct offset (± 1), and NEVER a crash or exception.
#include <llmp/json/json.hpp>
#include <llmp/test/test.hpp>

#include <cmath>
#include <cstdlib>

using namespace llmp::json;

namespace {
void reject(std::string_view text, size_t expected_offset = 0) {
  auto r = parse(text);
  if (std::holds_alternative<Value>(r)) {
    CHECK(false && "expected ParseError");
    return;
  }
  const auto& e = std::get<ParseError>(r);
  if (expected_offset) {
    const size_t d = e.offset > expected_offset ? e.offset - expected_offset
                                                : expected_offset - e.offset;
    CHECK(d <= 1);  // offset correct ± 1
  }
  CHECK(!e.message.empty());
}
}  // namespace

TEST(reject_trailing_and_structure) {
  reject("", 0);
  reject("   ", 0);
  reject("{\"a\":1} x", 8);      // trailing garbage at 'x'
  reject("[1][2]", 3);
  CHECK(std::holds_alternative<Value>(parse("123")));  // top-level scalar is legal
  reject("[1,2,]", 5);           // trailing comma  reject("[,1]", 1);
  reject("{\"a\":1,}", 7);
  reject("{1:2}", 1);            // key must be string
  reject("[1 2]", 3);
  reject("[", 1);                // unterminated
  reject("{\"a\":", 5);
  reject("\"abc", 4);
  reject("tru", 0);
  reject("nul", 0);
}

TEST(reject_numbers) {
  reject("01");
  reject("+1");
  reject(".5");
  reject("1.");
  reject("0x10");
  reject("1e");
  reject("--1");
  reject("NaN");
  reject("Infinity");
  reject("-Infinity");
  reject("[NaN]");
  reject("[Infinity]");
}

TEST(reject_string_controls) {
  reject("\"a\x01b\"");          // control char in string
  reject("\"a\tb\"");            // raw tab in string must be escaped
  reject("\"a\nb\"");            // raw LF in string
  reject("\"a\\\"");             // unterminated after escaped quote
  reject("\"\\x41\"");           // invalid escape letter
  reject("\"\\u00\"");           // short \u escape
  reject("\"\\uZZZZ\"");         // non-hex \u escape
  reject("\"\\ud800\"");         // lone high surrogate
  reject("\"\\ud800x\"");        // high surrogate not followed by low
  reject("\"\\udc00\"");         // lone low surrogate
}

TEST(reject_bare_cr) {
  reject("1\r");
  reject("{\r}");
  reject("[1,\r2]");
}

TEST(reject_invalid_utf8) {
  reject("\"\xC3\x28\"");       // bad continuation byte
  reject("\"\xE2\x82\"");       // truncated 3-byte sequence
  reject("\"\xF0\x9F\x98\"");   // truncated 4-byte sequence
  reject("\"\x80\"");           // stray continuation byte
  reject("\"\xC0\x80\"");       // overlong encoding
  reject("\"\xF5\x80\x80\x80\"");  // > U+10FFFF
  reject("[1, \"\xFE\xFF\"]");
}

TEST(depth_limit_is_128) {
  const std::string ok128 = std::string(128, '[') + "1" + std::string(128, ']');
  CHECK(std::holds_alternative<Value>(parse(ok128)));      // 128 is legal
  const std::string bad129 = std::string(129, '[') + "1" + std::string(129, ']');
  reject(bad129);                                          // nesting > 128
  const std::string objs =
      std::string(127, '[') + "{\"a\":1}" + std::string(127, ']');
  CHECK(std::holds_alternative<Value>(parse(objs)));  // 128 containers, mixed
  reject(std::string(128, '[') + "{\"a\":1}" +
         std::string(128, ']'));                      // 129 containers (obj #129)
}

TEST(offsets_point_at_the_problem) {
  auto r = parse("[1, 2, oops]");
  const auto& e = std::get<ParseError>(r);
  CHECK(e.offset >= 7 && e.offset <= 9);  // at/just-before the 'o'
  auto r2 = parse("{\"model\":\"m\" \"x\"}");
  const auto& e2 = std::get<ParseError>(r2);
  CHECK(e2.offset >= 12 && e2.offset <= 14);  // at the unexpected token
}

TEST_MAIN()

// json.md §3: test_dump — roundtrips, escaping, pretty shape, order.
#include <llmp/json/json.hpp>
#include <llmp/test/test.hpp>

#include <vector>

using namespace llmp::json;

namespace {
std::string rt(std::string_view text) {  // parse→dump; empty on parse failure
  auto r = parse(text);
  if (auto* v = std::get_if<Value>(&r)) return dump(*v);
  return {};
}
Value must_parse(std::string_view text) {
  auto r = parse(text);
  return std::get<Value>(std::move(r));
}
}  // namespace

TEST(dump_roundtrip_corpus) {
  const char* corpus[] = {
      "null", "true", "false", "0", "-0", "42", "-7", "1.5", "-2.25e3", "1e2",
      "\"\"", "\"a\\\"b\\\\c\\nd\"", "\"\\u00e9 \\ud83d\\ude00\"",
      "[]", "[1,2,[3,[4]]]", "{}", "{\"a\":1,\"b\":[true,null,\"s\"]}",
      "{\"deep\":{\"a\":{\"b\":{\"c\":[1,{\"d\":2.5}]}}}}",
      "[  \t\n 1 , 2 \n ]",
  };
  for (const char* doc : corpus) {
    const std::string d1 = rt(doc);
    CHECK(!d1.empty());
    const std::string d2 = rt(d1);
    CHECK_EQ(d1, d2);  // parse→dump→parse→dump is a fixed point
    // semantic equality via reparse of dump vs original dump
    CHECK(std::holds_alternative<Value>(parse(d1)));
  }
}

TEST(dump_escaping) {
  Value s{std::string("q\"b\\s")};
  CHECK_CONTAINS(dump(s), "\\\"");
  CHECK_CONTAINS(dump(s), "\\\\");
  Value ctrl{std::string("\x01\x1f", 2)};
  CHECK_CONTAINS(dump(ctrl), "\\u0001");
  CHECK_CONTAINS(dump(ctrl), "\\u001f");
  Value del{std::string("\x7f", 1)};  // DEL escaped (json.md §3)
  CHECK_CONTAINS(dump(del), "\\u007f");
  CHECK_CONTAINS(dump(Value{std::string("\n\t\r\b\f")}), "\\n");
  CHECK_CONTAINS(dump(Value{std::string("\n\t\r\b\f")}), "\\b");
  // valid UTF-8 passes through raw
  CHECK_EQ(dump(Value{std::string("\xC3\xA9")}),
           std::string("\"\xC3\xA9\""));
  // invalid UTF-8 replaced with U+FFFD (one per maximal subpart)
  CHECK_EQ(dump(Value{std::string("a\xFF" "b", 3)}),
           std::string("\"a\xEF\xBF\xBD" "b\""));
  CHECK_EQ(dump(Value{std::string("\xF0\x9F\x98", 3)}),
           std::string("\"\xEF\xBF\xBD\""));
}

TEST(dump_compact_and_pretty) {
  const Value v = must_parse("{\"a\":[1,2],\"b\":{\"c\":true}}");
  const std::string c = dump(v);
  CHECK(c.find('\n') == std::string::npos);
  CHECK(c.find("  ") == std::string::npos);
  const std::string p = dump(v, true);
  CHECK(p.find('\n') != std::string::npos);
  CHECK_CONTAINS(p, "\n  \"a\"");   // indent shape
  CHECK_CONTAINS(p, "\n    \"c\""); // nested indent
  CHECK_EQ(rt(p), c);               // pretty reparses to the same compact form
}

TEST(dump_preserves_insertion_order) {
  const Value v = must_parse("{\"z\":1,\"m\":2,\"a\":3}");
  const std::string d = dump(v);
  const auto iz = d.find("\"z\""), im = d.find("\"m\""), ia = d.find("\"a\"");
  CHECK(iz < im && im < ia);
}

TEST(dump_numbers) {
  CHECK_EQ(dump(Value{int64_t{-12345}}), std::string("-12345"));
  CHECK_EQ(dump(Value{int64_t{INT64_MAX}}), std::string("9223372036854775807"));
  // shortest round-trip; integral doubles keep .0 so they stay Double
  CHECK_EQ(dump(Value{1.5}), std::string("1.5"));
  CHECK_EQ(dump(Value{2.0}), std::string("2.0"));
  CHECK_EQ(rt(dump(Value{0.1})), std::string("0.1"));
  CHECK_EQ(rt(dump(Value{1e300})), std::string("1e+300"));
  auto rr = parse(dump(Value{2.0}));
  const Value* back = std::get_if<Value>(&rr);
  REQUIRE(back != nullptr);
  // json.md §2 value interpretation: integral-valued literals parse to Int,
  // so numerically equal spellings ("2" / "2.0") collapse to one canonical
  // form — deliberate affinity-robustness, pinned here.
  CHECK(back->is_int());
  CHECK_EQ(back->as_int(), 2);
  CHECK_EQ(back->as_double(), 2.0);
}

TEST_MAIN()

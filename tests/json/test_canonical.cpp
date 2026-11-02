// json.md §3 / llmp-spec §6.1: canonical_prompt acceptance matrix.
// String equality here IS digest equality (digest is a pure H2 over these bytes).
#include <llmp/json/json.hpp>
#include <llmp/test/test.hpp>

#include <string>

using namespace llmp::json;

namespace {
// fixture must parse; the optional is canonical_prompt's verdict.
std::optional<std::string> cp(std::string_view body) {
  auto r = parse(body);
  if (auto* v = std::get_if<Value>(&r)) return canonical_prompt(*v);
  CHECK(false && "fixture must parse");
  return std::nullopt;
}

const std::string kMsgs =
    "\"messages\":[{\"role\":\"system\",\"content\":\"You are helpful.\"},"
    "{\"role\":\"user\",\"content\":\"hi\"}]";
const std::string kBase = "{\"model\":\"m\"," + kMsgs + "}";

std::string with_volatile(std::string_view kv) {  // inject one volatile knob
  // knob text is `name":value` — add the opening quote of the key name.
  return "{\"" + std::string(kv) + "," + kBase.substr(1);  // inject after '{'
}
}  // namespace

TEST(volatile_keys_never_break_affinity) {
  const auto base = cp(kBase);
  CHECK(base.has_value());
  const char* knobs[] = {
      "temperature\":0.9", "stream\":true", "stream\":false",
      "max_tokens\":999", "max_completion_tokens\":7", "n\":3",
      "top_p\":0.5", "top_k\":40", "min_p\":0.05",
      "presence_penalty\":1", "frequency_penalty\":-1",
      "seed\":123", "stop\":[\"END\"]", "user\":\"alice\"",
      "logit_bias\":{\"5\":1}", "logprobs\":true", "top_logprobs\":3",
      "llmp_trace\":\"x\"", "llmp_anything\":1",
  };
  for (const char* k : knobs) {
    const auto c = cp(with_volatile(k));
    CHECK(c.has_value());
    CHECK_EQ(*c, *base);
  }
}

TEST(semantic_changes_break_affinity) {
  const auto base = cp(kBase);
  // different system message
  CHECK(cp("{\"model\":\"m\",\"messages\":[{\"role\":\"system\",\"content\":"
           "\"You are MEAN.\"},{\"role\":\"user\",\"content\":\"hi\"}]}") != base);
  // added tool
  const std::string tool =
      "{\"type\":\"function\",\"function\":{\"name\":\"f\"}}";
  CHECK(cp("{\"model\":\"m\"," + kMsgs + ",\"tools\":[" + tool + "]}") != base);
  // different tool set
  CHECK(cp("{\"model\":\"m\"," + kMsgs + ",\"tools\":[" + tool + "]}") !=
        cp("{\"model\":\"m\"," + kMsgs +
           ",\"tools\":[{\"type\":\"function\",\"function\":{\"name\":\"g\"}}]}"));
  // different tool_choice
  CHECK(cp("{\"model\":\"m\"," + kMsgs + ",\"tool_choice\":\"auto\"}") !=
        cp("{\"model\":\"m\"," + kMsgs + ",\"tool_choice\":\"required\"}"));
  // assistant-prefix turn (continuation vs generation)
  CHECK(cp("{\"model\":\"m\",\"messages\":[{\"role\":\"system\",\"content\":"
           "\"You are helpful.\"},{\"role\":\"user\",\"content\":\"hi\"},"
           "{\"role\":\"assistant\",\"content\":\"Well,\"}]}") != base);
  // unknown extra NON-volatile key (conservative blacklist)
  CHECK(cp("{\"model\":\"m\"," + kMsgs + ",\"future_knob\":1}") != base);
}

TEST(tool_call_turns_do_not_alias_plain_turns) {
  const std::string plain =
      "{\"messages\":[{\"role\":\"assistant\",\"content\":\"X\"}]}";
  const std::string with_tc =
      "{\"messages\":[{\"role\":\"assistant\",\"content\":\"X\","
      "\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\",\"function\":"
      "{\"name\":\"f\",\"arguments\":\"{}\"}}]}]}";
  CHECK(cp(with_tc) != cp(plain));
  // tool result messages: tool_call_id difference must break affinity
  const std::string r1 =
      "{\"messages\":[{\"role\":\"tool\",\"tool_call_id\":\"c1\","
      "\"content\":\"out\"}]}";
  const std::string r2 =
      "{\"messages\":[{\"role\":\"tool\",\"tool_call_id\":\"c2\","
      "\"content\":\"out\"}]}";
  CHECK(cp(r1) != cp(r2));
  // message `name` difference must break affinity
  CHECK(cp("{\"messages\":[{\"role\":\"user\",\"content\":\"t\",\"name\":\"a\"}]}") !=
        cp("{\"messages\":[{\"role\":\"user\",\"content\":\"t\",\"name\":\"b\"}]}"));
}

TEST(key_order_is_parse_order_pinned) {
  // Two tool bodies identical except key order INSIDE the tool definition.
  const std::string t1 =
      "{\"messages\":[],\"tools\":[{\"type\":\"function\",\"name\":\"f\"}]}";
  const std::string t2 =
      "{\"messages\":[],\"tools\":[{\"name\":\"f\",\"type\":\"function\"}]}";
  CHECK(cp(t1) != cp(t2));
  // tail key order (both non-volatile) matters too
  CHECK(cp("{\"messages\":[],\"model\":\"m\",\"tools\":[{}]}") !=
        cp("{\"messages\":[],\"tools\":[{}],\"model\":\"m\"}"));
}

TEST(chat_exact_layout) {
  // role 0x00 content 0x01 per message, 0x04 between; tail in body order.
  const auto c = cp("{\"messages\":[{\"role\":\"system\",\"content\":\"S\"},"
                    "{\"role\":\"user\",\"content\":\"U\"}]}");
  CHECK_EQ(*c, std::string("system\0S\x01\x04" "user\0U\x01", 17));
  // name as name 0x02; tool_calls/tool_call_id canonical-JSON + 0x03 each
  const auto m = cp("{\"messages\":[{\"role\":\"assistant\",\"content\":\"\","
                    "\"tool_calls\":[{\"id\":\"c\"}]}]}");
  CHECK_EQ(*m, std::string("assistant\0\x01" "[{\"id\":\"c\"}]\x03", 24));
  const auto t = cp("{\"messages\":[{\"role\":\"tool\",\"tool_call_id\":\"c\","
                    "\"content\":\"o\"}]}");
  CHECK_EQ(*t, std::string("tool\0o\x01" "\"c\"\x03", 11));
  // empty message array: empty canonical text, still valid
  const auto empty = cp("{\"messages\":[]}");
  CHECK_EQ(*empty, std::string(""));
  // tail is canonical JSON of present keys in body order (pair form)
  const auto tail = cp("{\"messages\":[],\"tools\":[{\"a\":1}]}");
  CHECK_EQ(*tail, std::string("{\"tools\":[{\"a\":1}]}"));
}

TEST(completions_forms) {
  const auto p_str = cp("{\"prompt\":\"Once\"}");
  CHECK_EQ(*p_str, std::string("Once"));
  // token array: decimal ids joined with ',' (pinned)
  const auto t123 = cp("{\"prompt\":[1,23]}");
  CHECK_EQ(*t123, std::string("1,23"));
  CHECK(t123 != cp("{\"prompt\":[12,3]}"));
  // mixed array: no separator (spec-accepted aliasing documented in impl)
  const auto mix = cp("{\"prompt\":[\"ab\",1]}");
  CHECK_EQ(*mix, std::string("ab1"));
  // object form: prompt_string raw, then remaining keys
  const auto obj = cp("{\"prompt\":{\"prompt_string\":\"P\",\"cache_salt\":[1]}}");
  CHECK_EQ(*obj, std::string("P" "{\"cache_salt\":[1]}"));
  // 0x05-separated suffix keys, body order; volatile keys skipped
  const auto suf = cp("{\"prompt\":\"Once\",\"input_prefix\":\"P\","
                      "\"input_suffix\":\"S\",\"max_tokens\":9,\"suffix\":\"Z\"}");
  CHECK_EQ(*suf, std::string("Once\x05P\x05S\x05Z", 10));
  // changing input_prefix breaks affinity
  CHECK(cp("{\"prompt\":\"O\",\"input_prefix\":\"A\"}") !=
        cp("{\"prompt\":\"O\",\"input_prefix\":\"B\"}"));
}

TEST(multipart_content) {
  const std::string pa =
      "{\"messages\":[{\"role\":\"user\",\"content\":[{\"type\":\"text\","
      "\"text\":\"a\"}]}]}";
  const std::string pb =
      "{\"messages\":[{\"role\":\"user\",\"content\":[{\"type\":\"text\","
      "\"text\":\"b\"}]}]}";
  CHECK(cp(pa) != cp(pb));
  // part order: [x,y] vs [y,x] differ
  CHECK(cp("{\"messages\":[{\"role\":\"u\",\"content\":[{\"t\":\"x\"},"
           "{\"t\":\"y\"}]}]}") !=
        cp("{\"messages\":[{\"role\":\"u\",\"content\":[{\"t\":\"y\"},"
           "{\"t\":\"x\"}]}]}"));
  // string content vs one-part array must not alias
  CHECK(cp("{\"messages\":[{\"role\":\"u\",\"content\":\"ab\"}]}") !=
        cp("{\"messages\":[{\"role\":\"u\",\"content\":[\"ab\"]}]}"));
  // exact: parts serialize as canonical JSON between 0x00 and 0x01
  const auto exact = cp(pa);
  CHECK_EQ(*exact,
           std::string("user\0", 5) + "[{\"type\":\"text\",\"text\":\"a\"}]" +
               "\x01");
}

TEST(digest_failures_are_nullopt) {
  CHECK(cp("{\"model\":\"m\"}") == std::nullopt);      // neither shape
  CHECK(cp("{}") == std::nullopt);
  CHECK(cp("[1,2]") == std::nullopt);                  // top-level array
  CHECK(cp("\"str\"") == std::nullopt);
  CHECK(cp("5") == std::nullopt);
  CHECK(cp("{\"messages\":\"not-an-array\"}") == std::nullopt);
  CHECK(cp("{\"messages\":{}}") == std::nullopt);      // chat w/o messages ARRAY
  CHECK(cp("{\"temperature\":1}") == std::nullopt);
  CHECK(cp("{\"prompt\":5}") == std::nullopt);         // scalar prompt: no form
  CHECK(cp("{\"prompt\":null}") == std::nullopt);      // matches header comment
}

TEST(chat_wins_when_both_present) {
  // messages marks chat (impl-documented); prompt then rides the tail,
  // so it still affects the digest instead of being silently ignored.
  const auto c = cp("{\"messages\":[{\"role\":\"u\",\"content\":\"x\"}],"
                    "\"prompt\":\"p\"}");
  CHECK_EQ(*c, std::string("u\0x\x01", 4) + "{\"prompt\":\"p\"}");
}

TEST_MAIN()

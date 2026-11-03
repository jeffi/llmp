// <llmp/http/sse.hpp> — SseObserver: observation only, frame-boundary safe
// across arbitrary TCP splits, CRLF/CR/LF, comments, [DONE], UTF-8 integrity.
#include <llmp/http/sse.hpp>

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <llmp/test/test.hpp>

using llmp::http::SseObserver;

namespace {

std::span<const std::byte> span(std::string_view text) {
  return {reinterpret_cast<const std::byte*>(text.data()), text.size()};  // NOLINT
}

// Feed a whole buffer in one call, collecting each dispatched payload.
std::vector<std::string> collect(std::string_view raw, bool* done_out = nullptr,
                                 std::size_t piece = 0) {
  std::vector<std::string> got;
  SseObserver obs;
  obs.on_event([&got](std::string_view data) { got.push_back(std::string(data)); });
  std::size_t pos = 0;
  while (pos < raw.size()) {
    const std::size_t n =
        piece == 0 ? raw.size() - pos : std::min(piece, raw.size() - pos);
    obs.feed(span(raw.substr(pos, n)));
    pos += n;
  }
  if (done_out != nullptr) *done_out = obs.done_seen();
  return got;
}

}  // namespace

TEST(sse_single_event) {
  const auto got = collect("data: hello\n\n");
  REQUIRE(got.size() == 1);
  const std::string first = got[0];
  CHECK_EQ(first, "hello");
}

TEST(sse_multi_event_buffer) {
  const auto got = collect(
      "data: one\n"
      "\n"
      "data: two\n"
      "\n"
      "data: three\n"
      "\n");
  CHECK_EQ(got.size(), std::size_t{3});
  REQUIRE(got.size() == 3);
  const std::string a = got[0];
  const std::string b = got[1];
  const std::string c = got[2];
  CHECK_EQ(a, "one");
  CHECK_EQ(b, "two");
  CHECK_EQ(c, "three");
}

TEST(sse_multiline_data_joins_with_newline) {
  // SSE law: several data: lines join with '\n', and the trailing LF of the
  // data buffer is dropped before dispatch.
  const auto got = collect("data: {\ndata: \"a\":1}\n\n");
  REQUIRE(got.size() == 1);
  const std::string joined = got[0];
  CHECK_EQ(joined, "{\n\"a\":1}");
}

TEST(sse_event_split_at_every_boundary) {
  const std::string raw =
      "event: delta\ndata: chunk-one\n\n: ping\n\ndata: chunk-two\n\n";
  std::vector<std::string> want = {"chunk-one", "chunk-two"};
  for (std::size_t piece = 1; piece <= raw.size(); ++piece) {
    const auto got = collect(raw, nullptr, piece);
    if (got != want)
      llmp::test::report(__FILE__, __LINE__,
                         "split mismatch at piece=" + std::to_string(piece) +
                             " got " + std::to_string(got.size()) + " events");
  }
  CHECK_TRUE(true);
}

TEST(sse_crlf_vs_lf_vs_cr) {
  const auto crlf = collect("data: a\r\n\r\ndata: b\r\n\r\n");
  REQUIRE(crlf.size() == 2);
  const std::string c0 = crlf[0];
  const std::string c1 = crlf[1];
  CHECK_EQ(c0, "a");
  CHECK_EQ(c1, "b");

  const auto lf = collect("data: a\ndata: b\n\n");
  REQUIRE(lf.size() == 1);
  const std::string l0 = lf[0];
  CHECK_EQ(l0, "a\nb");

  // CR alone terminates a line. A CR at the very end of the stream is
  // ambiguous (CR or the first half of CRLF), so the blank line that follows a
  // CR-terminated last line needs one more byte to be recognised.
  const auto cr = collect("data: a\r\r\n");
  REQUIRE(cr.size() == 1);
  const std::string r0 = cr[0];
  CHECK_EQ(r0, "a");

  {
    SseObserver obs;
    std::vector<std::string> got;
    obs.on_event([&got](std::string_view d) { got.push_back(std::string(d)); });
    obs.feed(span("data: a\r\r"));
    CHECK_EQ(got.size(), std::size_t{0});   // pending CR: not decided yet
    obs.feed(span("\n"));
    CHECK_EQ(got.size(), std::size_t{1});   // resolved once the next byte lands
    REQUIRE(got.size() == 1);
    const std::string pending = got[0];
    CHECK_EQ(pending, "a");
  }

  const auto mixed = collect("data: a\r\n\ndata: b\r\ndata: c\n\n");
  REQUIRE(mixed.size() == 2);
  const std::string m1 = mixed[1];
  CHECK_EQ(m1, "b\nc");
}

TEST(sse_comment_lines_are_ignored) {
  // ": ping" is exactly what llama.cpp emits for --sse-ping-interval.
  const auto got = collect(": ping\n\ndata: real\n: trailing comment\n\ndata: x\n\n");
  // A comment-only "event" dispatches nothing (empty data buffer, SSE law).
  CHECK_EQ(got.size(), std::size_t{2});
  REQUIRE(got.size() == 2);
  const std::string a = got[0];
  const std::string b = got[1];
  CHECK_EQ(a, "real");
  CHECK_EQ(b, "x");

  const auto only_comments = collect(": hello\n: world\n\n");
  CHECK_EQ(only_comments.size(), std::size_t{0});
}

TEST(sse_openai_done_marker) {
  bool done = false;
  const auto got = collect(
      "data: {\"choices\":[]}\n\ndata: [DONE]\n\n", &done);
  CHECK_EQ(got.size(), std::size_t{2});
  REQUIRE(got.size() == 2);
  const std::string last = got[1];
  CHECK_EQ(last, "[DONE]");
  CHECK(done);

  bool not_done = true;
  collect("data: {\"x\":1}\n\n", &not_done);
  CHECK_FALSE(not_done);
}

TEST(sse_utf8_survives_a_mid_codepoint_split) {
  // "data: café ✓ 🙂\n\n" fed one BYTE at a time: a codepoint may be cut in
  // half across the feed boundary; the observer must neither corrupt nor drop
  // it (it splits only on CR/LF, which never occur inside UTF-8 sequences).
  const std::string payload = "data: caf\xc3\xa9 \xe2\x9c\x93 \xf0\x9f\x99\x82\n\n";
  const auto whole = collect(payload);
  const auto bytewise = collect(payload, nullptr, 1);
  REQUIRE(whole.size() == 1);
  REQUIRE(bytewise.size() == 1);
  const std::string a = whole[0];
  const std::string b = bytewise[0];
  CHECK_EQ(b, a);
  CHECK_EQ(b, "caf\xc3\xa9 \xe2\x9c\x93 \xf0\x9f\x99\x82");
  CHECK_EQ(b.size(), std::size_t{14});  // caf(3) é(2) sp(1) ✓(3) sp(1) 🙂(4)
}

TEST(sse_field_rules) {
  // One leading space is stripped; further spaces are content. A field with no
  // colon is treated as a field with an empty value. Unknown fields ignored.
  const auto one_space = collect("data:novalue\n\n");
  REQUIRE(one_space.size() == 1);
  const std::string a = one_space[0];
  CHECK_EQ(a, "novalue");

  const auto two_spaces = collect("data:  two\n\n");
  REQUIRE(two_spaces.size() == 1);
  const std::string b = two_spaces[0];
  CHECK_EQ(b, " two");

  const auto unknown = collect("id: 7\nretry: 500\nevent: message\ndata: payload\n\n");
  REQUIRE(unknown.size() == 1);
  const std::string c = unknown[0];
  CHECK_EQ(c, "payload");

  // "data" with an empty value still dispatches an empty payload.
  const auto empty_data = collect("data:\n\n");
  CHECK_EQ(empty_data.size(), std::size_t{1});
  REQUIRE(empty_data.size() == 1);
  CHECK_EQ(empty_data[0].size(), std::size_t{0});

  // An event with no data field dispatches nothing.
  const auto no_data = collect("event: ping\n\n");
  CHECK_EQ(no_data.size(), std::size_t{0});
}

TEST(sse_empty_feed_and_no_callback) {
  SseObserver obs;
  obs.feed(std::span<const std::byte>{});           // must not throw
  obs.feed(span("data: nobody-listening\n\n"));     // no callback registered
  CHECK_FALSE(obs.done_seen());                     // accessors stay sane
  bool called = false;
  obs.on_event([&called](std::string_view) { called = true; });
  obs.feed(span("data: now-listening\n\n"));
  CHECK(called);
}

TEST(sse_large_payload_split) {
  // A big single event (bigger than a typical read buffer) split into 7-byte
  // pieces, plus a trailing [DONE] — nothing lost.
  std::string big = "data: ";
  for (int i = 0; i < 5000; ++i) big += static_cast<char>('a' + (i % 26));
  big += "\n\ndata: [DONE]\n\n";
  const auto got = collect(big, nullptr, 7);
  REQUIRE(got.size() == 2);
  CHECK_EQ(got[0].size(), std::size_t{5000});
  const std::string last = got[1];
  CHECK_EQ(last, "[DONE]");
}

TEST_MAIN()

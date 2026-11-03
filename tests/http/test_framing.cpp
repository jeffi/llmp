// <llmp/http/framing.hpp> — PURE codec tests, NO sockets (the shared seam of
// 00-infra §1.1 must compile and be testable on byte spans alone; this file
// includes nothing but the framing/message types and the testkit).
#include <llmp/http/framing.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <llmp/test/test.hpp>

using llmp::http::ChunkDecoder;
using llmp::http::Headers;
using llmp::http::Method;
using llmp::http::RequestLine;
using llmp::http::encode_chunk;
using llmp::http::encode_last_chunk;

namespace {

std::span<const std::byte> span(std::string_view text) {
  return {reinterpret_cast<const std::byte*>(text.data()), text.size()};  // NOLINT
}

std::string text(std::span<const std::byte> bytes) {
  std::string out(bytes.size(), '\0');
  for (std::size_t i = 0; i < bytes.size(); ++i)
    out[i] = static_cast<char>(bytes[i]);
  return out;
}

// Feed `raw` to a fresh decoder in pieces of at most `piece` bytes and collect
// everything it decodes plus the final result code.
struct Decoded {
  std::string bytes;
  ChunkDecoder::Result last = ChunkDecoder::Result::NeedMore;
  int chunk_completes = 0;
  bool saw_terminal = false;
  bool saw_malformed = false;
};

Decoded run(std::string_view raw, std::size_t piece) {
  Decoded out;
  ChunkDecoder dec;
  std::size_t pos = 0;
  while (pos < raw.size()) {
    const std::size_t n =
        piece == 0 ? raw.size() - pos : std::min(piece, raw.size() - pos);
    std::span<const std::byte> got;
    const ChunkDecoder::Result r = dec.feed(span(raw.substr(pos, n)), got);
    out.bytes += text(got);
    out.last = r;
    if (r == ChunkDecoder::Result::ChunkComplete) ++out.chunk_completes;
    if (r == ChunkDecoder::Result::Malformed) {
      out.saw_malformed = true;
      break;
    }
    if (r == ChunkDecoder::Result::Terminal) {
      out.saw_terminal = true;
      break;
    }
    pos += n;
  }
  return out;
}

}  // namespace

// ---------------------------------------------------------- request line ----
TEST(parse_request_line_goldens) {
  const auto get = llmp::http::parse_request_line("GET /v1/models HTTP/1.1");
  REQUIRE(get.has_value());
  CHECK(get->method == Method::Get);
  const std::string get_target = get->target;
  CHECK_EQ(get_target, "/v1/models");
  const std::string get_version = get->version;
  CHECK_EQ(get_version, "HTTP/1.1");

  const auto post = llmp::http::parse_request_line("POST /v1/chat/completions HTTP/1.1");
  REQUIRE(post.has_value());
  CHECK(post->method == Method::Post);
  const std::string post_target = post->target;
  CHECK_EQ(post_target, "/v1/chat/completions");

  const auto head = llmp::http::parse_request_line("HEAD /health HTTP/1.0");
  REQUIRE(head.has_value());
  CHECK(head->method == Method::Head);
  const std::string head_version = head->version;
  CHECK_EQ(head_version, "HTTP/1.0");

  const auto options = llmp::http::parse_request_line("OPTIONS * HTTP/1.1");
  REQUIRE(options.has_value());
  CHECK(options->method == Method::Options);

  const auto del = llmp::http::parse_request_line("DELETE /slots/3 HTTP/1.1");
  REQUIRE(del.has_value());
  CHECK(del->method == Method::Delete);

  // Query is carried in the target verbatim; the split into path+query is the
  // Server's job (http.md §2), and no decoding is applied.
  const auto q = llmp::http::parse_request_line(
      "GET /v1/models?stream=true%20x HTTP/1.1");
  REQUIRE(q.has_value());
  const std::string q_target = q->target;
  CHECK_EQ(q_target, "/v1/models?stream=true%20x");

  // A trailing CR (as it appears before the line's CRLF is stripped) tolerated.
  const auto cr = llmp::http::parse_request_line("GET /a HTTP/1.1\r");
  CHECK(cr.has_value());
}

TEST(parse_request_line_rejects) {
  CHECK_FALSE(llmp::http::parse_request_line("").has_value());
  CHECK_FALSE(llmp::http::parse_request_line("GET").has_value());
  CHECK_FALSE(llmp::http::parse_request_line("GET /only-two-parts").has_value());
  CHECK_FALSE(llmp::http::parse_request_line("GET  / HTTP/1.1").has_value());  // empty target
  CHECK_FALSE(llmp::http::parse_request_line("get / HTTP/1.1").has_value());   // lowercase method
  CHECK_FALSE(llmp::http::parse_request_line("PUT /x HTTP/1.1").has_value());  // not in Method set
  CHECK_FALSE(llmp::http::parse_request_line("TRACE /x HTTP/1.1").has_value());
  CHECK_FALSE(llmp::http::parse_request_line("PATCH /x HTTP/1.1").has_value());
  CHECK_FALSE(llmp::http::parse_request_line("GET / HTTP/2.0").has_value());
  CHECK_FALSE(llmp::http::parse_request_line("GET / HTTP/1.13").has_value());
  CHECK_FALSE(llmp::http::parse_request_line("GET / HTTP/1.1 extra").has_value());
  CHECK_FALSE(llmp::http::parse_request_line(" leading GET / HTTP/1.1").has_value());
  CHECK_FALSE(llmp::http::parse_request_line("GET /a\tb HTTP/1.1").has_value());  // control in target
}

// ----------------------------------------------------------- status line ----
TEST(parse_status_line_goldens) {
  const auto ok = llmp::http::parse_status_line("HTTP/1.1 200 OK");
  REQUIRE(ok.has_value());
  CHECK_EQ(ok->first, 200);
  const std::string ok_reason = ok->second;
  CHECK_EQ(ok_reason, "OK");

  const auto streaming = llmp::http::parse_status_line("HTTP/1.1 200 text/event-stream");
  CHECK(streaming.has_value());

  const auto n404 = llmp::http::parse_status_line("HTTP/1.0 404 Not Found");
  REQUIRE(n404.has_value());
  CHECK_EQ(n404->first, 404);
  const std::string reason = n404->second;
  CHECK_EQ(reason, "Not Found");  // spaces inside the reason are fine

  const auto cont = llmp::http::parse_status_line("HTTP/1.1 100 Continue");
  REQUIRE(cont.has_value());
  CHECK_EQ(cont->first, 100);

  // No reason phrase at all, and an empty one after the space: both legal.
  const auto bare = llmp::http::parse_status_line("HTTP/1.1 500");
  REQUIRE(bare.has_value());
  CHECK_EQ(bare->first, 500);
  CHECK_EQ(bare->second.size(), std::size_t{0});

  const auto cr = llmp::http::parse_status_line("HTTP/1.1 204 No Content\r");
  REQUIRE(cr.has_value());
  CHECK_EQ(cr->first, 204);
}

TEST(parse_status_line_rejects) {
  CHECK_FALSE(llmp::http::parse_status_line("").has_value());
  CHECK_FALSE(llmp::http::parse_status_line("HTTP/1.1").has_value());
  CHECK_FALSE(llmp::http::parse_status_line("HTTP/2.0 200 OK").has_value());
  CHECK_FALSE(llmp::http::parse_status_line("GET / HTTP/1.1").has_value());
  CHECK_FALSE(llmp::http::parse_status_line("HTTP/1.1 20 OK").has_value());     // 2 digits
  CHECK_FALSE(llmp::http::parse_status_line("HTTP/1.1 2000 OK").has_value());   // 4 digits
  CHECK_FALSE(llmp::http::parse_status_line("HTTP/1.1 2xx OK").has_value());
  CHECK_FALSE(llmp::http::parse_status_line("HTTP/1.1x200 OK").has_value());
  CHECK_FALSE(llmp::http::parse_status_line("HTTP/1.1 200x").has_value());
}

// ---------------------------------------------------------- header block ----
TEST(parse_header_block_goldens) {
  const auto h = llmp::http::parse_header_block(
      "Host: 127.0.0.1:8108\r\nContent-Type: application/json\r\n");
  REQUIRE(h.has_value());
  CHECK_EQ(h->size(), std::size_t{2});
  REQUIRE(h->size() == 2);
  const std::string name0 = (*h)[0].first;
  const std::string value0 = (*h)[0].second;
  CHECK_EQ(name0, "Host");
  CHECK_EQ(value0, "127.0.0.1:8108");
  const std::string value1 = (*h)[1].second;
  CHECK_EQ(value1, "application/json");

  // Without the trailing CRLF (the caller split on the blank line).
  const auto no_final =
      llmp::http::parse_header_block("A: 1\r\nB: 2");
  REQUIRE(no_final.has_value());
  CHECK_EQ(no_final->size(), std::size_t{2});

  // An empty header block is legal (no fields).
  const auto empty = llmp::http::parse_header_block("");
  REQUIRE(empty.has_value());
  CHECK_EQ(empty->size(), std::size_t{0});
  const auto only_crlf = llmp::http::parse_header_block("\r\n");
  REQUIRE(only_crlf.has_value());
  CHECK_EQ(only_crlf->size(), std::size_t{0});
}

TEST(parse_header_block_weird_but_legal) {
  // Empty field value.
  const auto empty_value = llmp::http::parse_header_block("X-Empty:\r\nX-After: 1\r\n");
  REQUIRE(empty_value.has_value());
  REQUIRE(empty_value->size() == 2);
  const std::string empty = (*empty_value)[0].second;
  CHECK_EQ(empty.size(), std::size_t{0});
  const std::string after = (*empty_value)[1].second;
  CHECK_EQ(after, "1");

  // Value that is only OWS collapses to empty (RFC 9110 §5.5).
  const auto ows = llmp::http::parse_header_block("X-Ows:   \t \r\n");
  REQUIRE(ows.has_value());
  REQUIRE(ows->size() == 1);
  const std::string ows_value = (*ows)[0].second;
  CHECK_EQ(ows_value.size(), std::size_t{0});

  // Leading/trailing OWS stripped, inner OWS kept; colon inside the value.
  const auto trimmed = llmp::http::parse_header_block(
      "X-A: \tspaced  value\t\r\nX-B: a:b:c\r\nX-T: text/event-stream; charset=utf-8\r\n");
  REQUIRE(trimmed.has_value());
  REQUIRE(trimmed->size() == 3);
  const std::string a = (*trimmed)[0].second;
  const std::string b = (*trimmed)[1].second;
  const std::string t = (*trimmed)[2].second;
  CHECK_EQ(a, "spaced  value");
  CHECK_EQ(b, "a:b:c");
  CHECK_EQ(t, "text/event-stream; charset=utf-8");

  // Obs-text (UTF-8) is allowed in a value; the name keeps its original case.
  const auto utf8 = llmp::http::parse_header_block("X-Utf8: caf\xc3\xa9\r\n");
  REQUIRE(utf8.has_value());
  REQUIRE(utf8->size() == 1);
  const std::string utf8_value = (*utf8)[0].second;
  CHECK_EQ(utf8_value, "caf\xc3\xa9");
}

TEST(parse_header_block_rejects) {
  // obs-fold continuations are REJECTED (http.md §2), both SP and HTAB forms.
  CHECK_FALSE(llmp::http::parse_header_block("A: 1\r\n folded\r\n").has_value());
  CHECK_FALSE(llmp::http::parse_header_block("A: 1\r\n\tfolded\r\n").has_value());
  CHECK_FALSE(llmp::http::parse_header_block(" folded: 1\r\n").has_value());
  // Bare LF is not a line ending here.
  CHECK_FALSE(llmp::http::parse_header_block("A: 1\nB: 2\r\n").has_value());
  CHECK_FALSE(llmp::http::parse_header_block("A: 1\rB: 2\r\n").has_value());
  // A blank line INSIDE the block is malformed (the block ends there).
  CHECK_FALSE(llmp::http::parse_header_block("A: 1\r\n\r\nB: 2\r\n").has_value());
  // Missing colon, empty name, whitespace in name, control characters.
  CHECK_FALSE(llmp::http::parse_header_block("no-colon-line\r\n").has_value());
  CHECK_FALSE(llmp::http::parse_header_block(": novalue\r\n").has_value());
  CHECK_FALSE(llmp::http::parse_header_block("Bad Name: 1\r\n").has_value());
  CHECK_FALSE(llmp::http::parse_header_block("Bad\x01Name: 1\r\n").has_value());
  CHECK_FALSE(llmp::http::parse_header_block("A: has\x01control\r\n").has_value());
  CHECK_FALSE(llmp::http::parse_header_block(std::string_view("A: nul\0here\r\n", 13)).has_value());
}

// ---------------------------------------------------------- serialization ----
TEST(serialize_request_line_goldens) {
  const std::string get = llmp::http::serialize_request_line(Method::Get, "/health");
  CHECK_EQ(get, "GET /health HTTP/1.1\r\n");
  const std::string post =
      llmp::http::serialize_request_line(Method::Post, "/v1/chat/completions?x=1");
  CHECK_EQ(post, "POST /v1/chat/completions?x=1 HTTP/1.1\r\n");
  const std::string head = llmp::http::serialize_request_line(Method::Head, "/");
  CHECK_EQ(head, "HEAD / HTTP/1.1\r\n");

  // Round-trip through the parser.
  const auto back = llmp::http::parse_request_line(
      get.substr(0, get.size() - 2));
  REQUIRE(back.has_value());
  CHECK(back->method == Method::Get);
  const std::string target = back->target;
  CHECK_EQ(target, "/health");
}

TEST(serialize_status_line_goldens) {
  const std::string ok = llmp::http::serialize_status_line(200, "OK");
  CHECK_EQ(ok, "HTTP/1.1 200 OK\r\n");
  const std::string noreason = llmp::http::serialize_status_line(500, "");
  CHECK_EQ(noreason, "HTTP/1.1 500\r\n");  // no dangling space
  const auto back = llmp::http::parse_status_line(ok.substr(0, ok.size() - 2));
  REQUIRE(back.has_value());
  CHECK_EQ(back->first, 200);
  const std::string reason = back->second;
  CHECK_EQ(reason, "OK");
}

TEST(serialize_headers_goldens) {
  Headers h;
  h.add("Content-Type", "application/json");
  h.add("X-Empty", "");
  h.add("Connection", "keep-alive");
  const std::string out = llmp::http::serialize_headers(h);
  CHECK_EQ(out,
           "Content-Type: application/json\r\n"
           "X-Empty: \r\n"
           "Connection: keep-alive\r\n");
  // Canonical CRLF block: every line terminated, no trailing blank line — the
  // caller adds the head-terminating CRLF.
  CHECK(out.ends_with("\r\n"));
  CHECK_FALSE(out.ends_with("\r\n\r\n"));
  const auto back = llmp::http::parse_header_block(out);
  REQUIRE(back.has_value());
  CHECK_EQ(back->size(), std::size_t{3});
  REQUIRE(back->size() == 3);
  const std::string empty_value = (*back)[1].second;
  CHECK_EQ(empty_value.size(), std::size_t{0});
  const std::string empty_name = (*back)[1].first;
  CHECK_EQ(empty_name, "X-Empty");
}

// ------------------------------------------------------------ chunk decode ----
TEST(chunk_decode_whole_stream_in_one_feed) {
  const std::string raw = "5\r\nhello\r\n6\r\nworld!\r\n0\r\n\r\n";
  const Decoded d = run(raw, 0);
  CHECK(d.saw_terminal);
  CHECK_EQ(d.bytes, "helloworld!");
  // One feed reports one Result: the Terminal result subsumes the chunk
  // completions inside it (the byte-exactness above is the invariant).
  CHECK_EQ(d.chunk_completes, 0);
}

TEST(chunk_decode_byte_at_a_time) {
  const std::string raw = "5\r\nhello\r\n6\r\nworld!\r\n0\r\n\r\n";
  const Decoded d = run(raw, 1);
  CHECK(d.saw_terminal);
  CHECK_EQ(d.bytes, "helloworld!");
  CHECK_EQ(d.chunk_completes, 2);
}

TEST(chunk_decode_splits_at_every_boundary) {
  // Extensions, multiple chunks, trailers: feeding this stream with a piece
  // size of 1..len must produce identical decoded bytes every time — which
  // covers splitting mid-size-line, mid-extension, mid-data and mid-CRLF.
  const std::string raw =
      "4;name=value;flag\r\ndata\r\n"
      "3;a\r\nxyz\r\n"
      "0\r\n"
      "X-Trail-1: one\r\n"
      "X-Trail-2: two\r\n"
      "\r\n";
  const std::string want = "dataxyz";
  for (std::size_t piece = 1; piece <= raw.size(); ++piece) {
    const Decoded d = run(raw, piece);
    if (!d.saw_terminal) llmp::test::report(__FILE__, __LINE__, "no terminal at piece=" + std::to_string(piece));
    if (d.bytes != want) llmp::test::report(__FILE__, __LINE__,
                                "decoded mismatch at piece=" + std::to_string(piece));
    if (piece == 1 && d.chunk_completes != 2)
      llmp::test::report(__FILE__, __LINE__, "chunk count wrong at piece=" + std::to_string(piece));
  }
  CHECK_TRUE(true);
}

TEST(chunk_decode_zero_length_terminator_only) {
  const Decoded d = run("0\r\n\r\n", 0);
  CHECK(d.saw_terminal);
  CHECK_EQ(d.bytes.size(), std::size_t{0});
  CHECK_EQ(d.chunk_completes, 0);
  // Sticky: further feeds keep reporting Terminal with no bytes.
  ChunkDecoder dec;
  std::span<const std::byte> out;
  CHECK(dec.feed(span("0\r\n\r\n"), out) == ChunkDecoder::Result::Terminal);
  CHECK(dec.feed(span("GET / HTTP/1.1\r\n"), out) == ChunkDecoder::Result::Terminal);
  CHECK_EQ(out.size(), std::size_t{0});
}

TEST(chunk_decode_uppercase_hex_and_big_size) {
  const std::string body(4096, 'q');
  std::string raw = "1000\r\n" + body + "\r\n0\r\n\r\n";
  const Decoded d = run(raw, 733);
  CHECK(d.saw_terminal);
  CHECK_EQ(d.bytes.size(), body.size());
  const std::string upper = "A\r\n0123456789\r\n0\r\n\r\n";
  const Decoded u = run(upper, 0);
  CHECK(u.saw_terminal);
  const std::string u_bytes = u.bytes;
  CHECK_EQ(u_bytes, "0123456789");
}

TEST(chunk_decode_malformed_is_sticky) {
  // Non-hex size.
  CHECK(run("zz\r\nhi\r\n0\r\n\r\n", 0).saw_malformed);
  // Size line with no CRLF terminator (bare LF).
  CHECK(run("2\nhi\r\n0\r\n\r\n", 0).saw_malformed);
  // Missing CRLF after chunk data.
  CHECK(run("2\r\nhiXY\r\n0\r\n\r\n", 0).saw_malformed);
  // Size line with leading whitespace / sign is not a valid chunk-size.
  CHECK(run(" 2\r\nhi\r\n0\r\n\r\n", 0).saw_malformed);
  CHECK(run("+2\r\nhi\r\n0\r\n\r\n", 0).saw_malformed);
  // Empty size line.
  CHECK(run("\r\nhi\r\n", 0).saw_malformed);
  // Junk before a chunk-size line.
  CHECK(run("hello\r\n", 0).saw_malformed);

  ChunkDecoder dec;
  std::span<const std::byte> out;
  CHECK(dec.feed(span("zz\r\n"), out) == ChunkDecoder::Result::Malformed);
  CHECK(dec.feed(span("anything"), out) == ChunkDecoder::Result::Malformed);  // sticky
}

TEST(chunk_decode_needs_more_is_not_an_error) {
  ChunkDecoder dec;
  std::span<const std::byte> out;
  CHECK(dec.feed(span("5"), out) == ChunkDecoder::Result::NeedMore);
  CHECK_EQ(out.size(), std::size_t{0});
  CHECK(dec.feed(span("\r\nhel"), out) == ChunkDecoder::Result::NeedMore);
  const std::string partial = text(out);
  CHECK_EQ(partial, "hel");
  CHECK(dec.feed(span("lo"), out) == ChunkDecoder::Result::NeedMore);
  const std::string more = text(out);
  CHECK_EQ(more, "lo");
  // A chunk is "complete" only once its trailing CRLF has been consumed: the
  // CR alone is not enough (mid-CRLF split), so the notification lands on the
  // feed that carries the LF.
  CHECK(dec.feed(span("\r"), out) == ChunkDecoder::Result::NeedMore);
  CHECK(dec.feed(span("\n0\r\n"), out) == ChunkDecoder::Result::ChunkComplete);
  CHECK(dec.feed(span("\r"), out) == ChunkDecoder::Result::NeedMore);
  CHECK(dec.feed(span("\n"), out) == ChunkDecoder::Result::Terminal);
}

TEST(chunk_decode_empty_feed_is_harmless) {
  ChunkDecoder dec;
  std::span<const std::byte> out;
  CHECK(dec.feed(std::span<const std::byte>{}, out) == ChunkDecoder::Result::NeedMore);
  CHECK_EQ(out.size(), std::size_t{0});
}

// ------------------------------------------------------------ chunk encode ----
TEST(encode_chunk_goldens) {
  const std::string hello = encode_chunk(span("hello"));
  CHECK_EQ(hello, "5\r\nhello\r\n");
  const std::string ten = encode_chunk(span("0123456789"));
  CHECK_EQ(ten, "a\r\n0123456789\r\n");           // lowercase hex
  const std::string big = encode_chunk(span(std::string(255, 'x')));
  CHECK(big.starts_with("ff\r\n"));
  CHECK_EQ(big.size(), std::size_t{255 + 6});
  const std::string last = encode_last_chunk();
  CHECK_EQ(last, "0\r\n\r\n");
}

TEST(encode_decode_round_trip_1mib) {
  // Pinned byte-exactness (http.md §2): 1 MiB through encode_chunk and back
  // through ChunkDecoder at a spread of feed sizes.
  std::mt19937_64 rng(0x51477u);
  std::string payload(1U << 20, '\0');
  for (std::size_t i = 0; i < payload.size(); ++i)
    payload[i] = static_cast<char>((rng() >> 11) & 0xffU);

  std::string stream;
  std::size_t pos = 0;
  int chunks = 0;
  while (pos < payload.size()) {
    std::size_t n = static_cast<std::size_t>(rng() % 65536U) + 1U;
    if (n > payload.size() - pos) n = payload.size() - pos;
    const std::string piece = payload.substr(pos, n);
    if ((chunks & 3) == 1) {
      // hand-frame one chunk with an extension to prove extensions are parsed
      // and ignored by the decoder.
      char head[64];
      const int len = std::snprintf(head, sizeof head, "%zx;ext=%d\r\n", n, chunks);
      stream.append(head, static_cast<std::size_t>(len));
      stream += piece;
      stream += "\r\n";
    } else {
      stream += encode_chunk(span(piece));
    }
    pos += n;
    ++chunks;
  }
  stream += encode_last_chunk();

  for (const std::size_t piece : {std::size_t{1}, std::size_t{7}, std::size_t{4096},
                                  std::size_t{1} << 20}) {
    const Decoded d = run(stream, piece);
    if (!d.saw_terminal)
      llmp::test::report(__FILE__, __LINE__, "1MiB: no terminal, piece=" + std::to_string(piece));
    if (d.bytes.size() != payload.size())
      llmp::test::report(__FILE__, __LINE__, "1MiB: size drift, piece=" + std::to_string(piece));
    if (d.bytes != payload)
      llmp::test::report(__FILE__, __LINE__, "1MiB: byte drift, piece=" + std::to_string(piece));
  }
  CHECK_TRUE(true);
}

TEST(framing_types_are_standalone) {
  // The seam must be usable with nothing but these types: no fd, no clock, no
  // allocation policy. (scripts/header-purity.sh compiles the header alone;
  // this case pins the enum values the transport layer switches on.)
  CHECK(static_cast<int>(ChunkDecoder::Result::NeedMore) == 0);
  CHECK(static_cast<int>(ChunkDecoder::Result::ChunkComplete) == 1);
  CHECK(static_cast<int>(ChunkDecoder::Result::Malformed) == 2);
  CHECK(static_cast<int>(ChunkDecoder::Result::Terminal) == 3);
  RequestLine line{Method::Get, "/x", "HTTP/1.1"};
  CHECK(line.method == Method::Get);
}

TEST_MAIN()

// tests/integration — the harness's OWN HTTP/1.1 reader (`itest::RawConn`,
// proc_env.hpp) against byte boundaries it does not control.
//
// RawConn is what every choreographed scenario in this directory waits on, so a
// defect in its framing is indistinguishable from a defect in llmp: it looks like
// a request that never finishes. This file exists because of #12, where a read
// landing exactly at the end of a chunk-size line left `parse()` looping with no
// cursor progress at 100% CPU. Inside the parser, `await_complete()`'s absolute
// deadline is never re-checked, so nothing reported anything for four minutes and
// ctest's flat `--timeout 240` did the killing — on macOS and on Linux, on any
// branch. The backtrace (`parse` over `string::append`) is in the issue.
//
// The promise under test is narrow and absolute: however the bytes are
// fragmented, the reader either advances or returns to its caller to wait for
// more. It never spins, and it never loses partial state — a later read resumes
// the same buffer, which is what makes "need more bytes" a wait rather than a
// failure.
//
// No llmp and no mockllama here, deliberately: the "server" is a listening socket
// this thread writes fragments into, which is the only way to CHOOSE a boundary.
// The boundaries that matter are the ones TCP is free to invent — a proxy flushing
// each SSE chunk as its own write, and a reader woken between two segments,
// produce them without anyone deciding to.
#include <chrono>
#include <string>
#include <string_view>

#include <sys/socket.h>
#include <unistd.h>

#include "proc_env.hpp"

using namespace itest;

namespace {

constexpr const char* kHead = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
constexpr const char* kChunked = "5\r\nhello\r\n0\r\n\r\n";  // body "hello" + last chunk
constexpr const char* kCl = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello";

// A one-connection server on an ephemeral port (bind 0 + getsockname: no reserved
// range to collide with, nothing for a leaked process to keep holding).
struct FragServer {
  int listener = -1;
  int peer = -1;
  uint16_t port = 0;

  FragServer() {
    listener = ::socket(AF_INET, SOCK_STREAM, 0);
    const int on = 1;
    ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    REQUIRE_MSG(::bind(listener, (sockaddr*)&a, sizeof a) == 0, "bind :0 failed");
    REQUIRE_MSG(::listen(listener, 1) == 0, "listen failed");
    socklen_t len = sizeof a;
    REQUIRE_MSG(::getsockname(listener, (sockaddr*)&a, &len) == 0, "getsockname failed");
    port = ntohs(a.sin_port);
  }
  ~FragServer() {
    if (peer >= 0) ::close(peer);
    if (listener >= 0) ::close(listener);
  }
  void accept() {
    peer = ::accept(listener, nullptr, nullptr);
    REQUIRE_MSG(peer >= 0, "accept failed");
#ifdef SO_NOSIGPIPE
    const int on = 1;  // macOS has no MSG_NOSIGNAL; the peer may vanish mid-test
    ::setsockopt(peer, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
  }
  void frag(std::string_view s) {
    size_t sent = 0;
    while (sent < s.size()) {
      const ssize_t n = ::send(peer, s.data() + sent, s.size() - sent, LLMP_SEND_NOSIGNAL);
      REQUIRE_MSG(n > 0, "server-side send failed");
      sent += static_cast<size_t>(n);
    }
  }
};

// The client half: connected, with a request on the wire so the exchange looks
// like every other RawConn use (keep-alive, one response per connection).
struct Client {
  RawConn conn;
  bool go(uint16_t port) {
    if (!conn.connect(port, latency(5000))) return false;
    return conn.post("/v1/chat/completions", "{}");
  }
};

// await_complete, and how long it actually took. The elapsed figure IS the
// assertion: a parser that does not break when it needs more bytes never returns,
// so the bound only has to be unreachable for a spin — which costs nothing,
// because a spin is unbounded while a real wait stops at its deadline. Ten times
// the budget is slack no loaded runner exhausts.
std::chrono::milliseconds await_ms(RawConn& c, std::chrono::milliseconds budget,
                                   bool* done) {
  const auto t0 = std::chrono::steady_clock::now();
  const bool d = c.await_complete(budget);
  if (done) *done = d;
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t0);
}

}  // namespace

TEST(silent_server_returns_at_the_deadline_and_never_spins) {
  // The shape that would have caught #12 without knowing the byte pattern: a
  // server that answers nothing. The wait must come back FALSE at its deadline,
  // in about the deadline, and the caller must stay alive to assert it.
  FragServer srv;
  Client cli;
  REQUIRE_MSG(cli.go(srv.port), "connect/post to the fragment server failed");
  srv.accept();
  bool done = true;
  const auto ms = await_ms(cli.conn, latency(300), &done);
  CHECK_FALSE(done);
  CHECK_TRUE(ms.count() >= 0 && ms < latency(3000));
}

TEST(read_boundary_at_the_end_of_a_chunk_size_line_does_not_spin) {
  // #12 itself: the head parses, the chunk size is known (0x1a = 26 bytes), and
  // the payload has not arrived — so the buffer ends exactly at the size line's
  // CRLF, `pos == buf_.size()` and the bytes needed are zero. Without a break the
  // parse loop re-enters with the cursor and the count unchanged, forever.
  FragServer srv;
  Client cli;
  REQUIRE_MSG(cli.go(srv.port), "connect/post to the fragment server failed");
  srv.accept();
  srv.frag(std::string(kHead) + "1a\r\n");

  bool done = true;
  const auto ms = await_ms(cli.conn, latency(300), &done);
  CHECK_FALSE(done);  // 26 bytes are owed; nothing has arrived to pay them
  CHECK_TRUE(ms < latency(3000));

  // "Need more bytes" is a WAIT, not a lost response: the same buffer resumes.
  srv.frag("01234567890123456789012345\r\n0\r\n\r\n");
  REQUIRE_MSG(cli.conn.await_complete(latency(3000)),
              "framing never completed after the payload arrived");
  CHECK_EQ(cli.conn.body().size(), size_t{26});
  CHECK_EQ(cli.conn.status(), 200);
}

TEST(chunked_response_fed_one_byte_at_a_time_completes) {
  // The general guard, and it needs no cleverness: if ANY branch of the parser
  // fails to break when the bytes it wants are not there, walking every boundary
  // in the response finds it. Head, size lines, payload, chunk CRLFs, the
  // terminating chunk — 59 boundaries, each one a place a segment can end.
  FragServer srv;
  Client cli;
  REQUIRE_MSG(cli.go(srv.port), "connect/post to the fragment server failed");
  srv.accept();
  const std::string whole = std::string(kHead) + kChunked;
  for (size_t i = 0; i < whole.size(); ++i) {
    srv.frag(whole.substr(i, 1));
    bool done = false;
    const auto ms = await_ms(cli.conn, latency(5), &done);
    CHECK_TRUE(ms < latency(200));  // each step returns; a spin fails the FIRST
    if (done) break;                // // one that cannot progress, at i≈0
  }
  REQUIRE_MSG(cli.conn.await_complete(latency(3000)), "one-byte framing never completed");
  CHECK_EQ(cli.conn.body(), std::string("hello"));
  CHECK_TRUE(cli.conn.done());
}

TEST(status_line_and_headers_split_across_reads) {
  // The head has its own boundary set: the status line, a header name, the
  // colon-free middle of a value, and the terminator CRLFs split down the middle.
  FragServer srv;
  Client cli;
  REQUIRE_MSG(cli.go(srv.port), "connect/post to the fragment server failed");
  srv.accept();
  for (std::string_view part :
       {"HTTP/1.1 20", "0 OK\r", "\nTransfer-Encod", "ing: ch", "unked\r\n", "\r", "\n"})
    srv.frag(part);  // exactly one terminator CRLF, split down its middle
  REQUIRE_MSG(cli.conn.await_head(latency(3000)), "head never parsed across fragments");
  CHECK_EQ(cli.conn.status(), 200);
  srv.frag(kChunked);
  REQUIRE_MSG(cli.conn.await_complete(latency(3000)), "body never completed");
  CHECK_EQ(cli.conn.body(), std::string("hello"));
}

TEST(content_length_body_split_at_every_byte_completes) {
  // The non-chunked branch, same discipline: it decides "done" from the count, so
  // it has to be willing to read nothing and wait on every one of its boundaries.
  FragServer srv;
  Client cli;
  REQUIRE_MSG(cli.go(srv.port), "connect/post to the fragment server failed");
  srv.accept();
  for (size_t i = 0; i < std::string_view(kCl).size(); ++i) {
    srv.frag(std::string_view(kCl).substr(i, 1));
    bool done = false;
    const auto ms = await_ms(cli.conn, latency(5), &done);
    CHECK_TRUE(ms < latency(200));
    if (done) break;
  }
  REQUIRE_MSG(cli.conn.await_complete(latency(3000)), "CL body never completed");
  CHECK_EQ(cli.conn.body(), std::string("hello"));
}

int main(int argc, char** argv) {
  resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}

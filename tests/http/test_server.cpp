// Server behavior over loopback (http.md §4 test_server_basic + _stream).
// Raw sockets are used as the client so the assertions describe the wire, not
// llmp::http::Client's view of it.
#include <llmp/test/test.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <llmp/http/server.hpp>
#include <llmp/util/signal.hpp>
#include <llmp/util/time.hpp>

#include "http_test.hpp"

using httptest::bytes_of;
using httptest::Headers;
using httptest::Duration;
using httptest::EchoLog;
using httptest::RawConn;
using httptest::request_text;
using httptest::TestServer;
using llmp::http::Server;

namespace {

int status_of(const std::string& response) {
  if (response.compare(0, 5, "HTTP/") != 0) return -1;
  const std::size_t sp = response.find(' ', 9);
  if (sp == std::string::npos) return -1;
  return std::atoi(response.substr(9, sp - 9).c_str());
}

bool has_line(const std::string& response, std::string_view line) {
  return response.find(line) != std::string::npos;
}

// Body of a Content-Length framed response that has already fully arrived.
std::string body_of(const std::string& response) {
  const std::size_t sep = response.find("\r\n\r\n");
  if (sep == std::string::npos) return {};
  return response.substr(sep + 4);
}

// Body of a chunked response, de-framed by hand (test-side independence from
// the library codec).
std::string chunked_body_of(std::string_view raw) {
  const std::size_t sep = raw.find("\r\n\r\n");
  if (sep == std::string::npos) return {};
  std::string_view rest = raw.substr(sep + 4);
  std::string out;
  for (;;) {
    const std::size_t eol = rest.find("\r\n");
    if (eol == std::string_view::npos) break;
    const std::size_t semi = rest.substr(0, eol).find(';');
    const std::string size_text =
        std::string(rest.substr(0, semi == std::string_view::npos ? eol : semi));
    const unsigned long n = std::strtoul(size_text.c_str(), nullptr, 16);
    if (n == 0) break;
    if (rest.size() < eol + 2 + n) break;
    out.append(rest.substr(eol + 2, n));
    rest = rest.substr(eol + 2 + n + 2);
  }
  return out;
}

}  // namespace

// ------------------------------------------------------------ basic echo ----
TEST(server_echo_two_requests_one_connection_keep_alive) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());

  REQUIRE(conn.send(request_text("GET", "/health")));
  const std::string r1 = conn.recv_until("\r\n\r\n", llmp::test::latency(1000));
  CHECK_EQ(status_of(r1), 200);

  REQUIRE(conn.send(request_text("POST", "/echo", "payload-one")));
  const std::string r2 = conn.recv_until("payload-one", llmp::test::latency(1000));
  CHECK_EQ(status_of(r2), 200);
  CHECK_EQ(body_of(r2), "payload-one");
  CHECK(has_line(r2, "Content-Length: 11"));

  // ONE connection served both requests: the server saw two requests from the
  // same peer, and the connection is still open (no EOF).
  CHECK_TRUE(llmp::test::wait_until([&] { return log.requests.load() >= 2; },
                                    llmp::test::latency(1000)));
  CHECK_EQ(log.distinct_conns(), std::size_t{1});
  CHECK_FALSE(conn.wait_eof(llmp::test::latency(50)));
}

TEST(server_connection_close_is_honored) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  REQUIRE(conn.send(request_text("GET", "/x", {}, "Connection: close")));
  const std::string r = conn.recv_until("\r\n\r\n", llmp::test::latency(1000));
  CHECK_EQ(status_of(r), 200);
  CHECK(has_line(r, "Connection: close"));
  CHECK_TRUE(conn.wait_eof(llmp::test::latency(500)));
  CHECK_EQ(log.requests.load(), 1);
}

TEST(server_http10_peer_gets_cl_or_close) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());

  // (a) handler sends Content-Length → CL framing, connection closed (1.0
  // peers are not kept alive unless they ask for it).
  RawConn c1(server.port());
  REQUIRE(c1.ok());
  REQUIRE(c1.send(request_text("GET", "/a", {}, {}, /*http10=*/true)));
  const std::string r1 = c1.recv_until("\r\n\r\n", llmp::test::latency(1000));
  CHECK_EQ(status_of(r1), 200);
  CHECK(has_line(r1, "Content-Length: 0"));
  CHECK_FALSE(has_line(r1, "Transfer-Encoding: chunked"));
  CHECK_TRUE(c1.wait_eof(llmp::test::latency(500)));

  // (b) streaming handler without CL → close-delimited raw body, never chunked.
  TestServer stream_server([](llmp::http::Request&&, Server::Sink& sink) {
    Headers h;
    h.add("Content-Type", "text/plain");
    sink.write_head(200, h);
    sink.write_chunk(httptest::span_of("close-delimited"));
  });
  REQUIRE(stream_server.listening());
  RawConn c2(stream_server.port());
  REQUIRE(c2.ok());
  REQUIRE(c2.send(request_text("GET", "/b", {}, {}, /*http10=*/true)));
  const std::string r2 = c2.recv_until("close-delimited", llmp::test::latency(1000));
  CHECK_FALSE(has_line(r2, "Transfer-Encoding"));
  CHECK(has_line(r2, "Connection: close"));
  const std::string r2_body = body_of(r2);
  CHECK_EQ(r2_body, "close-delimited");
  CHECK_TRUE(c2.wait_eof(llmp::test::latency(500)));
  CHECK_EQ(log.requests.load(), 1);
}

TEST(server_head_request_has_head_only) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  REQUIRE(conn.send(request_text("HEAD", "/models")));
  const std::string r = conn.recv_until("\r\n\r\n", llmp::test::latency(1000));
  CHECK_EQ(status_of(r), 200);
  // No chunked framing on a HEAD response, and no body bytes after the head.
  CHECK_FALSE(has_line(r, "Transfer-Encoding"));
  const std::string body = body_of(r);
  CHECK_EQ(body.size(), std::size_t{0});
  CHECK_EQ(log.requests.load(), 1);
}

// ------------------------------------------------------- Expect: 100 -------
TEST(server_expect_100_continue) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  // Head first, with Expect — the body only goes out after the interim reply.
  REQUIRE(conn.send(request_text("POST", "/upload", {},
                                 "Expect: 100-continue\r\nContent-Length: 9")));
  const std::string interim = conn.recv_until("100 Continue\r\n\r\n",
                                             llmp::test::latency(1000));
  CHECK(interim.find("HTTP/1.1 100 Continue\r\n\r\n") != std::string::npos);
  REQUIRE(conn.send("payload-9"));
  const std::string final_resp = conn.recv_until("payload-9", llmp::test::latency(1000));
  CHECK_EQ(status_of(final_resp), 200);
  CHECK_EQ(body_of(final_resp), "payload-9");
  CHECK_EQ(log.requests.load(), 1);
  {
    std::lock_guard<std::mutex> lock(log.mtx);
    const std::string body = log.bodies.empty() ? std::string() : log.bodies[0];
    CHECK_EQ(body, "payload-9");
  }
}

TEST(server_expect_100_not_sent_when_validation_fails) {
  // Body over --max-body-bytes: the 413 goes out directly, no 100 (llmp-spec §8),
  // and the connection is closed after the response.
  EchoLog log;
  TestServer server(httptest::echo_handler(&log), 32U << 10, /*max_body=*/16, 16,
                    Duration{30000});
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  REQUIRE(conn.send(request_text("POST", "/big", {},
                                 "Expect: 100-continue\r\nContent-Length: 40")));
  const std::string r = conn.recv_until("\r\n\r\n", llmp::test::latency(1000));
  CHECK_EQ(status_of(r), 413);
  CHECK_FALSE(r.find("100 Continue") != std::string::npos);
  CHECK_TRUE(conn.wait_eof(llmp::test::latency(500)));
  CHECK_EQ(log.requests.load(), 0);
}

// ------------------------------------------------------------- limits ------
TEST(server_header_block_too_large_is_431) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log), /*max_header=*/512, 1U << 20, 16,
                    Duration{30000});
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  std::string huge = "X-Big: ";
  huge.append(4096, 'k');
  huge += "\r\n";
  REQUIRE(conn.send(request_text("GET", "/x", {}, huge)));
  const std::string r = conn.recv_until("\r\n\r\n", llmp::test::latency(1000));
  CHECK_EQ(status_of(r), 431);
  CHECK_TRUE(conn.wait_eof(llmp::test::latency(500)));
  CHECK_EQ(log.requests.load(), 0);
}

TEST(server_url_too_long_is_414) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  std::string path = "/x?q=";
  path.append(9000, 'v');  // > 8 KiB URL+query limit (llmp-spec §8)
  REQUIRE(conn.send(request_text("GET", path)));
  const std::string r = conn.recv_until("\r\n\r\n", llmp::test::latency(1000));
  CHECK_EQ(status_of(r), 414);
  CHECK_TRUE(conn.wait_eof(llmp::test::latency(500)));
  CHECK_EQ(log.requests.load(), 0);
}

TEST(server_body_too_large_is_413_and_closes) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log), 32U << 10, /*max_body=*/1024, 16,
                    Duration{30000});
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  std::string body(4096, 'x');
  REQUIRE(conn.send(request_text("POST", "/big", body)));
  const std::string r = conn.recv_until("\r\n\r\n", llmp::test::latency(1000));
  CHECK_EQ(status_of(r), 413);
  CHECK_TRUE(conn.wait_eof(llmp::test::latency(500)));
  CHECK_EQ(log.requests.load(), 0);
}

TEST(server_chunked_oversized_body_is_413) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log), 32U << 10, /*max_body=*/16, 16,
                    Duration{30000});
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  REQUIRE(conn.send(request_text("POST", "/big", {}, "Transfer-Encoding: chunked")));
  // 32 bytes streamed against a 16-byte --max-body-bytes: the mid-body 413
  // fires as soon as the decoded body crosses the cap (§8), and the connection
  // closes after the response.
  REQUIRE(conn.send("20\r\n0123456789abcdef0123456789abcdef\r\n"));
  const std::string r = conn.recv_until("\r\n\r\n", llmp::test::latency(1000));
  CHECK_EQ(status_of(r), 413);
  CHECK_TRUE(conn.wait_eof(llmp::test::latency(500)));
}

TEST(server_chunked_request_body_is_decoded) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log), 32U << 10, 1U << 20, 16,
                    Duration{30000});
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  REQUIRE(conn.send(request_text("POST", "/chunked", {},
                                 "Transfer-Encoding: chunked")));
  // Extensions on the size line must be parsed and ignored.
  REQUIRE(conn.send("5;name=v\r\nhello\r\n"));
  REQUIRE(conn.send("6\r\nworld!\r\n"));
  REQUIRE(conn.send("0\r\nX-Trail: ignored\r\n\r\n"));
  const std::string r = conn.recv_until("helloworld!", llmp::test::latency(1000));
  CHECK_EQ(status_of(r), 200);
  CHECK_EQ(body_of(r), "helloworld!");
  CHECK_EQ(log.requests.load(), 1);
  {
    std::lock_guard<std::mutex> lock(log.mtx);
    const std::string body = log.bodies.empty() ? std::string() : log.bodies[0];
    CHECK_EQ(body, "helloworld!");
  }
}

// ------------------------------------------------------- capacity / caps ---
TEST(server_over_cap_answers_503) {
  std::atomic<bool> release{false};
  TestServer server(
      [&release](llmp::http::Request&&, Server::Sink& sink) {
        while (!release.load(std::memory_order_relaxed) &&
               !llmp::util::stop_requested().load(std::memory_order_relaxed))
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        Headers h;
        h.add("Content-Length", "1");
        sink.write_head(200, h);
        sink.write_chunk(httptest::span_of("k"));
      },
      32U << 10, 1U << 20, /*max_conns=*/1, Duration{30000});
  REQUIRE(server.listening());

  RawConn busy_conn(server.port());
  REQUIRE(busy_conn.ok());
  REQUIRE(busy_conn.send(request_text("GET", "/slow")));
  REQUIRE(llmp::test::wait_until([&] { return server.active() == 1; },
                                 llmp::test::latency(1000)));

  // A second connection over the cap gets an immediate 503 with a minimal body
  // and no worker thread (http.md §2).
  RawConn extra(server.port());
  REQUIRE(extra.ok());
  REQUIRE(extra.send(request_text("GET", "/also")));
  const std::string r = extra.recv_until("\r\n\r\n", llmp::test::latency(1000));
  CHECK_EQ(status_of(r), 503);
  CHECK(has_line(r, "Connection: close"));
  CHECK_TRUE(extra.wait_eof(llmp::test::latency(500)));

  release.store(true);
  const std::string r1 = busy_conn.recv_until("k", llmp::test::latency(1000));
  CHECK_EQ(status_of(r1), 200);
  // active_conns() counts live connection workers (thread-per-connection): the
  // worker is released once its peer goes away.
  busy_conn.close();
  CHECK_TRUE(llmp::test::wait_until([&] { return server.active() == 0; },
                                    llmp::test::latency(1000)));
}

TEST(server_active_conns_tracks_live_workers) {
  std::atomic<bool> release{false};
  EchoLog log;
  TestServer server(
      [&release, &log](llmp::http::Request&&, Server::Sink& sink) {
        log.requests.fetch_add(1);
        while (!release.load(std::memory_order_relaxed) &&
               !llmp::util::stop_requested().load(std::memory_order_relaxed))
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        Headers h;
        h.add("Content-Length", "0");
        sink.write_head(200, h);
      },
      32U << 10, 1U << 20, /*max_conns=*/8, Duration{30000});
  REQUIRE(server.listening());
  CHECK_EQ(server.active(), 0);
  std::vector<RawConn> conns;
  conns.emplace_back(server.port());
  conns.emplace_back(server.port());
  conns.emplace_back(server.port());
  for (auto& c : conns) REQUIRE(c.send(request_text("GET", "/hold")));
  CHECK_TRUE(llmp::test::wait_until([&] { return server.active() == 3; },
                                    llmp::test::latency(1000)));
  release.store(true);
  CHECK_TRUE(llmp::test::wait_until([&] {
    return server.active() == 3;
  }, llmp::test::latency(1000)));  // still 3: keep-alive workers stay parked
  for (auto& c : conns) c.close();
  CHECK_TRUE(llmp::test::wait_until([&] { return server.active() == 0; },
                                    llmp::test::latency(1000)));
  CHECK_EQ(log.requests.load(), 3);
}

// ---------------------------------------------------- pipelining / errors ---
TEST(server_pipelining_bytes_close_the_connection) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  // Two requests in ONE write: pipelining is not supported, so after the
  // first response the connection closes (§2).
  const std::string two =
      request_text("GET", "/first") + request_text("POST", "/second", "second-body");
  REQUIRE(conn.send(two));
  const std::string r = conn.recv_until("\r\n\r\n", llmp::test::latency(1000));
  CHECK_EQ(status_of(r), 200);
  CHECK_TRUE(conn.wait_eof(llmp::test::latency(500)));
  CHECK_TRUE(llmp::test::wait_until([&] { return log.requests.load() >= 1; },
                                    llmp::test::latency(500)));
  CHECK_EQ(log.requests.load(), 1);
}

TEST(server_malformed_request_line_is_400) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  for (const char* bad : {"NOTAMETHOD / HTTP/1.1\r\nHost: x\r\n\r\n",
                          "GET /onlytwoparts\r\n\r\n",
                          "GET / HTTP/9.9\r\nHost: x\r\n\r\n",
                          "\r\n\r\n"}) {
    RawConn conn(server.port());
    REQUIRE(conn.ok());
    REQUIRE(conn.send(bad));
    const std::string r = conn.recv_until("\r\n\r\n", llmp::test::latency(1000));
    CHECK_EQ(status_of(r), 400);
    CHECK_TRUE(conn.wait_eof(llmp::test::latency(500)));
  }
  CHECK_EQ(log.requests.load(), 0);
  // …and the server is still healthy for a well-formed request afterwards.
  RawConn ok(server.port());
  REQUIRE(ok.ok());
  REQUIRE(ok.send(request_text("GET", "/after")));
  CHECK_EQ(status_of(ok.recv_until("\r\n\r\n", llmp::test::latency(1000))), 200);
}

TEST(server_malformed_header_block_is_400) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  // Whitespace in a field name, and an obs-fold continuation: both rejected
  // (http.md §2 "obs-fold rejected").
  for (const char* bad : {"GET / HTTP/1.1\r\nBad Header: 1\r\n\r\n",
                          "GET / HTTP/1.1\r\nHost: x\r\n folded-continuation\r\n\r\n",
                          "GET / HTTP/1.1\nHost: x\r\n\r\n"}) {
    RawConn conn(server.port());
    REQUIRE(conn.ok());
    REQUIRE(conn.send(bad));
    const std::string r = conn.recv_until("\r\n\r\n", llmp::test::latency(1000));
    CHECK_EQ(status_of(r), 400);
    CHECK_TRUE(conn.wait_eof(llmp::test::latency(500)));
  }
  CHECK_EQ(log.requests.load(), 0);
}

TEST(server_handler_exception_answers_500_and_server_survives) {
  EchoLog log;
  int calls = 0;
  TestServer server(
      [&calls, &log](llmp::http::Request&&, Server::Sink& sink) {
        log.requests.fetch_add(1);
        ++calls;
        if (calls == 1) throw std::runtime_error("handler exploded");
        Headers h;
        h.add("Content-Length", "2");
        sink.write_head(200, h);
        sink.write_chunk(httptest::span_of("ok"));
      },
      32U << 10, 1U << 20, 16, Duration{30000});
  REQUIRE(server.listening());
  RawConn c1(server.port());
  REQUIRE(c1.ok());
  REQUIRE(c1.send(request_text("GET", "/boom")));
  const std::string r1 = c1.recv_until("\r\n\r\n", llmp::test::latency(1000));
  CHECK_EQ(status_of(r1), 500);
  CHECK_TRUE(c1.wait_eof(llmp::test::latency(500)));

  // The connection thread and the process survived: next request succeeds.
  RawConn c2(server.port());
  REQUIRE(c2.ok());
  REQUIRE(c2.send(request_text("GET", "/fine")));
  const std::string r2 = c2.recv_until("ok", llmp::test::latency(1000));
  CHECK_EQ(status_of(r2), 200);
  CHECK_EQ(body_of(r2), "ok");
}

// ------------------------------------------------------------- timeouts ----
TEST(server_idle_timeout_closes_quietly_between_requests) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log), 32U << 10, 1U << 20, 16,
                    /*idle_timeout=*/Duration{200});
  REQUIRE(server.listening());

  // (a) a connection that never sends anything is closed after the idle time.
  RawConn silent(server.port());
  REQUIRE(silent.ok());
  CHECK_TRUE(silent.wait_eof(llmp::test::latency(1500)));

  // (b) a keep-alive connection is closed once it goes silent between
  // requests — the §8 idle timer measures keep-alive silence only.
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  REQUIRE(conn.send(request_text("GET", "/one")));
  CHECK_EQ(status_of(conn.recv_until("\r\n\r\n", llmp::test::latency(1000))), 200);
  CHECK_TRUE(conn.wait_eof(llmp::test::latency(1500)));
}

// ---------------------------------------------------------- streaming ------
TEST(server_streamed_chunks_arrive_incrementally) {
  // SSE-style handler: a chunk written by the handler must reach the peer
  // before the handler finishes (no buffering above the kernel, http.md §3).
  std::atomic<bool> go{false};
  TestServer server(
      [&go](llmp::http::Request&&, Server::Sink& sink) {
        Headers h;
        h.add("Content-Type", "text/event-stream");
        sink.write_head(200, h);
        sink.write_chunk(httptest::span_of("data: one\n\n"));
        while (!go.load(std::memory_order_relaxed) &&
               !llmp::util::stop_requested().load(std::memory_order_relaxed))
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        sink.write_chunk(httptest::span_of("data: two\n\n"));
      },
      32U << 10, 1U << 20, 16, Duration{30000});
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  REQUIRE(conn.send(request_text("POST", "/stream", "{}")));

  const std::string first = conn.recv_until("data: one", llmp::test::latency(1000));
  CHECK(has_line(first, "200 OK"));
  CHECK(has_line(first, "Transfer-Encoding: chunked"));
  CHECK(has_line(first, "Content-Type: text/event-stream"));
  CHECK_FALSE(chunked_body_of(first).find("data: two") != std::string::npos);

  const auto before = std::chrono::steady_clock::now();
  go.store(true);
  const std::string rest = conn.recv_until("data: two", llmp::test::latency(1000));
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - before);
  CHECK(rest.find("data: two") != std::string::npos);
  CHECK(elapsed <= llmp::test::latency(20));  // flush-per-write, no buffering
}

TEST(server_client_gone_and_probe_hangup_mid_stream) {
  std::atomic<bool> probe_seen{false};
  std::atomic<bool> gone_seen{false};
  TestServer server(
      [&](llmp::http::Request&&, Server::Sink& sink) {
        Headers h;
        h.add("Content-Type", "text/event-stream");
        sink.write_head(200, h);
        for (int i = 0; i < 500 && !sink.client_gone(); ++i) {
          if (i > 2) sink.probe_hangup() ? probe_seen.store(true) : void();
          sink.write_chunk(httptest::span_of("data: tick\n\n"));
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        gone_seen.store(sink.client_gone());
      },
      32U << 10, 1U << 20, 16, Duration{30000});
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  REQUIRE(conn.send(request_text("POST", "/sse", "{}")));
  CHECK(conn.recv_until("data: tick", llmp::test::latency(1000)).size() > 0);
  conn.close();  // the peer hangs up mid-stream
  CHECK_TRUE(llmp::test::wait_until([&] { return gone_seen.load(); },
                                    llmp::test::latency(2000)));
  CHECK(probe_seen.load() || gone_seen.load());
}

TEST(server_sink_content_length_mismatch_closes) {
  // §2: with Content-Length in the handler head, write_chunk writes RAW bytes
  // and finish() validates bytes-sent == CL. A short body must therefore close
  // the connection instead of leaving a keep-alive peer desynchronised.
  TestServer server(
      [](llmp::http::Request&&, Server::Sink& sink) {
        Headers h;
        h.add("Content-Length", "10");
        sink.write_head(200, h);
        sink.write_chunk(httptest::span_of("1234"));
      },
      32U << 10, 1U << 20, 16, Duration{30000});
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  REQUIRE(conn.send(request_text("GET", "/short")));
  const std::string r = conn.recv_until("1234", llmp::test::latency(1000));
  CHECK_FALSE(has_line(r, "Transfer-Encoding"));
  CHECK_EQ(body_of(r), "1234");
  CHECK_TRUE(conn.wait_eof(llmp::test::latency(500)));
}

TEST(server_sink_content_length_is_never_duplicated) {
  // RFC 9110 §6.1: a message with a repeated Content-Length is invalid. The
  // framing decision owns the field, so a handler that spelled it (every
  // write_json_response / respond_error does) must not get it twice, and a
  // handler that spelled it twice must be normalized down to one.
  std::size_t head_len = 0;
  auto count_cl = [](const std::string& head) {
    std::size_t n = 0;
    for (std::size_t at = head.find("Content-Length:"); at != std::string::npos;
         at = head.find("Content-Length:", at + 1))
      ++n;
    return n;
  };

  TestServer server(
      [&](llmp::http::Request&&, Server::Sink& sink) {
        Headers h;
        h.add("Content-Length", "5");
        if (head_len == 2) h.add("Content-Length", "5");  // deliberate double
        sink.write_head(200, h);
        sink.write_chunk(httptest::span_of("hello"));
      },
      32U << 10, 1U << 20, 16, Duration{30000});
  REQUIRE(server.listening());

  head_len = 1;
  RawConn one(server.port());
  REQUIRE(one.ok());
  REQUIRE(one.send(request_text("GET", "/once")));
  const std::string r1 = one.recv_until("hello", llmp::test::latency(1000));
  CHECK_EQ(status_of(r1), 200);
  CHECK_EQ(count_cl(r1.substr(0, r1.find("\r\n\r\n"))), std::size_t{1});
  CHECK(has_line(r1, "Content-Length: 5"));
  CHECK_FALSE(has_line(r1, "Transfer-Encoding"));

  head_len = 2;
  RawConn two(server.port());
  REQUIRE(two.ok());
  REQUIRE(two.send(request_text("GET", "/twice")));
  const std::string r2 = two.recv_until("hello", llmp::test::latency(1000));
  CHECK_EQ(count_cl(r2.substr(0, r2.find("\r\n\r\n"))), std::size_t{1});
  CHECK_EQ(body_of(r2), "hello");
}

TEST(server_sink_write_abort_ends_a_stalled_stream_promptly) {
  // The status stream holds one worker open and keeps writing until the peer is
  // gone. A peer that stops reading would otherwise pin that worker for the
  // pinned 30 s write budget (and push shutdown out to the drain window's
  // forced socket shutdown); the predicate must end it inside a poll slice.
  std::atomic<bool> abort_now{false};
  std::atomic<bool> returned{false};
  std::atomic<bool> saw_gone{false};
  TestServer server(
      [&](llmp::http::Request&&, Server::Sink& sink) {
        sink.set_write_abort([&] { return abort_now.load(); });
        const std::string blob(64 << 10, 'x');
        for (int i = 0; i < 8192 && !sink.client_gone(); ++i)  // 512 MiB offered
          sink.write_chunk(httptest::span_of(blob));
        saw_gone.store(sink.client_gone());
        returned.store(true);
      },
      32U << 10, 1U << 20, 16, Duration{30000});
  REQUIRE(server.listening());

  RawConn conn(server.port());  // never read from: buffers fill, the write stalls
  REQUIRE(conn.ok());
  REQUIRE(conn.send(request_text("GET", "/stream")));
  std::this_thread::sleep_for(llmp::test::latency(200));  // let it wedge
  CHECK_FALSE(returned.load());                           // still inside the write

  const auto before = std::chrono::steady_clock::now();
  abort_now.store(true);
  CHECK_TRUE(llmp::test::wait_until([&] { return returned.load(); },
                                    llmp::test::latency(3000)));
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - before)
                           .count();
  CHECK_TRUE(elapsed < 3000);  // the abort, not the 30 s write budget
  CHECK_TRUE(saw_gone.load());
}

TEST(server_sink_write_abort_before_the_first_byte_writes_nothing) {
  // The predicate is consulted before the first write, not only between poll
  // slices: a server already stopping must not emit a response head at all.
  std::atomic<bool> returned{false};
  std::atomic<bool> gone{false};
  TestServer server(
      [&](llmp::http::Request&&, Server::Sink& sink) {
        sink.set_write_abort([] { return true; });
        sink.write_head(200, Headers{});
        sink.write_chunk(httptest::span_of("never-sent"));
        gone.store(sink.client_gone());
        returned.store(true);
      },
      32U << 10, 1U << 20, 16, Duration{30000});
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  REQUIRE(conn.send(request_text("GET", "/abort")));
  CHECK_TRUE(llmp::test::wait_until([&] { return returned.load(); },
                                    llmp::test::latency(1000)));
  CHECK_TRUE(gone.load());
  CHECK_EQ(conn.recv(llmp::test::latency(100)).find("never-sent"),
           std::string::npos);
}

TEST(server_sink_cl_mode_streams_raw_bytes) {
  // The same rule, matching case: CL bytes delivered exactly, keep-alive kept.
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  REQUIRE(conn.send(request_text("POST", "/b1m", std::string(70000, 'z'))));
  std::string got;
  while (got.size() < 70000 + 40) {
    got += conn.recv(llmp::test::latency(1000));
    if (got.find("\r\n\r\n") != std::string::npos &&
        got.size() >= 40 + 70000)
      break;
  }
  CHECK_EQ(status_of(got), 200);
  CHECK_EQ(body_of(got).size(), std::size_t{70000});
  CHECK_FALSE(has_line(got, "Transfer-Encoding: chunked"));
  CHECK_FALSE(conn.wait_eof(llmp::test::latency(50)));  // still keep-alive
}

// -------------------------------------------------------------- shutdown ---
TEST(server_stop_completes_inflight_request_without_hanging) {
  std::atomic<bool> entered{false};
  std::atomic<bool> stopped{false};
  TestServer server(
      [&](llmp::http::Request&&, Server::Sink& sink) {
        entered.store(true);
        std::this_thread::sleep_for(llmp::test::latency(100));
        Headers h;
        h.add("Content-Length", "4");
        sink.write_head(200, h);
        sink.write_chunk(httptest::span_of("late"));
      },
      32U << 10, 1U << 20, 16, Duration{30000});
  REQUIRE(server.listening());
  RawConn conn(server.port());
  REQUIRE(conn.ok());
  REQUIRE(conn.send(request_text("GET", "/inflight")));
  REQUIRE(llmp::test::wait_until([&] { return entered.load(); },
                                 llmp::test::latency(1000)));

  // stop() while a handler is mid-flight: the response still goes out and the
  // accept loop + worker join promptly (no hang, no detached thread, §4.4).
  std::thread stopper([&] {
    server.stop();
    stopped.store(true);
  });
  CHECK_TRUE(llmp::test::wait_until([&] { return stopped.load(); },
                                    llmp::test::latency(5000)));
  stopper.join();

  const std::string r = conn.recv_until("late", llmp::test::latency(1000));
  CHECK_EQ(status_of(r), 200);
  CHECK_EQ(body_of(r), "late");
  CHECK_EQ(server.active(), 0);
}

TEST_MAIN()



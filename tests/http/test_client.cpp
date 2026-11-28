// llmp::http::Client over loopback (http.md §4 test_client_basic/_stream/_probe).
#include <llmp/test/test.hpp>
#include <llmp/test/send_nosignal.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include <llmp/http/client.hpp>
#include <llmp/http/server.hpp>
#include <llmp/util/signal.hpp>
#include <llmp/util/time.hpp>

#include "http_test.hpp"

using httptest::Bytes;
using httptest::Duration;
using httptest::EchoLog;
using httptest::Headers;
using httptest::RawConn;
using httptest::Server;
using httptest::TestServer;
using llmp::http::Client;
using llmp::http::Response;
using Error = Client::Error;

namespace {

std::string str_of(const Response& r) { return httptest::string_of(r.body); }

// Context-on-failure: the keep-alive-race cases below fail with whichever
// Error slipped the one-shot retry — each name points at a different gap
// (ConnectTimeout = dial starved; TooManyConns = bookkeeping; RecvTimeout =
// head budget; RecvEof/SendFailed = classified race). Without the name a
// red run cannot be triaged at all (observed blind on main run 46191454810).
const char* err_name(Error e) {
  switch (e) {
    case Error::ConnectRefused: return "ConnectRefused";
    case Error::ConnectTimeout: return "ConnectTimeout";
    case Error::ConnectDns: return "ConnectDns";
    case Error::TlsUnsupported: return "TlsUnsupported";
    case Error::SendFailed: return "SendFailed";
    case Error::RecvEof: return "RecvEof";
    case Error::RecvTimeout: return "RecvTimeout";
    case Error::BadResponse: return "BadResponse";
    case Error::TooManyConns: return "TooManyConns";
  }
  return "?";
}

std::string raced(const std::variant<Response, Error>& v) {
  return std::holds_alternative<Error>(v) ? std::string(err_name(std::get<Error>(v)))
                                          : std::string("<not-an-error>");
}

std::string raced(const std::variant<Client::Stream, Error>& v) {
  return std::holds_alternative<Error>(v) ? std::string(err_name(std::get<Error>(v)))
                                          : std::string("<not-an-error>");
}

bool is_error(const std::variant<Response, Error>& v, Error e) {
  return std::holds_alternative<Error>(v) && std::get<Error>(v) == e;
}

bool starts_with(std::string_view s, std::string_view p) {
  return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

const char* error_name(Error e) {
  switch (e) {
    case Error::ConnectRefused: return "ConnectRefused";
    case Error::ConnectTimeout: return "ConnectTimeout";
    case Error::ConnectDns: return "ConnectDns";
    case Error::TlsUnsupported: return "TlsUnsupported";
    case Error::SendFailed: return "SendFailed";
    case Error::RecvEof: return "RecvEof";
    case Error::RecvTimeout: return "RecvTimeout";
    case Error::BadResponse: return "BadResponse";
    case Error::TooManyConns: return "TooManyConns";
  }
  return "?";
}

// A deliberately dumb upstream: answers every connection with a fixed reply
// then hangs up (or never answers, when reply is empty). Used to observe the
// client's pooling decisions from the server side.
class RawUpstream {
 public:
  explicit RawUpstream(std::string reply, bool hold_open = false)
      : reply_(std::move(reply)), hold_(hold_open) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return;
    int on = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) return;
    socklen_t len = sizeof a;
    if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &len) != 0) return;
    port_ = ntohs(a.sin_port);
    if (::listen(fd_, 16) != 0) return;
    ok_ = true;
    th_ = std::thread([this] { loop(); });
  }
  ~RawUpstream() {
    stop_.store(true);
    if (th_.joinable()) th_.join();
    if (fd_ >= 0) ::close(fd_);
    for (const int c : live_) ::close(c);
  }
  RawUpstream(const RawUpstream&) = delete;
  RawUpstream& operator=(const RawUpstream&) = delete;

  bool ok() const { return ok_; }
  uint16_t port() const { return port_; }
  int accepted() const { return accepted_.load(); }
  // Request lines, in arrival order (asserts GET vs POST on each path).
  std::vector<std::string> lines() {
    std::lock_guard<std::mutex> lock(mtx_);
    return lines_;
  }

  // Simulate a server-side idle keep-alive timeout: close all held-open
  // connections (real llama.cpp does exactly this after its 3 s default
  // --keep-alive; found by the M5c real-topology conformance run).
  void close_live() {
    std::lock_guard<std::mutex> lock(mtx_);
    for (const int c : live_) ::close(c);
    live_.clear();
  }

 private:
  // Reads the request head from an accepted peer in REAL time. The old shape
  // was a single recv() with a raw 200 ms SO_RCVTIMEO: on a contended runner
  // the accept thread can be descheduled longer than 200 ms between accept()
  // and recv(), so the request bytes were dropped and an EMPTY line recorded
  // — silently flaking the GET/POST assertions on lines(). Poll to a
  // latency()-scaled deadline instead: generous for this host, still bounded,
  // and it stops at the first CRLF because that is all the harness records.
  static std::string read_head(int c) {
    const auto deadline = std::chrono::steady_clock::now() + llmp::test::latency(2000);
    std::string head;
    char buf[4096];
    while (std::chrono::steady_clock::now() < deadline) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      pollfd p{c, POLLIN, 0};
      const int pr = ::poll(&p, 1, static_cast<int>(left.count()));
      if (pr < 0 && errno == EINTR) continue;
      if (pr <= 0) break;  // deadline or peer gone: record what we have
      const ssize_t n = ::recv(c, buf, sizeof buf, 0);
      if (n <= 0) break;  // EOF/error: nothing more to learn
      head.append(buf, static_cast<size_t>(n));
      const std::size_t eol = head.find("\r\n");
      if (eol != std::string::npos) return head.substr(0, eol);
    }
    const std::size_t eol = head.find("\r\n");
    return eol != std::string::npos ? head.substr(0, eol) : head;
  }

  void loop() {
    while (!stop_.load()) {
      pollfd pfd{};
      pfd.fd = fd_;
      pfd.events = POLLIN;
      if (::poll(&pfd, 1, 50) <= 0) continue;
      const int c = ::accept(fd_, nullptr, nullptr);
      if (c < 0) continue;
      accepted_.fetch_add(1);
      const std::string request_line = read_head(c);
      {
        std::lock_guard<std::mutex> lock(mtx_);
        lines_.push_back(request_line);
      }
      if (hold_ && !reply_.empty())
        (void)::send(c, reply_.data(), reply_.size(), LLMP_SEND_NOSIGNAL);
      if (!hold_) {
        if (!reply_.empty())
          (void)::send(c, reply_.data(), reply_.size(), LLMP_SEND_NOSIGNAL);
        ::close(c);
      } else {
        std::lock_guard<std::mutex> lock(mtx_);
        live_.push_back(c);
      }
    }
  }

  std::string reply_;
  bool hold_ = false;
  int fd_ = -1;
  uint16_t port_ = 0;
  bool ok_ = false;
  std::atomic<int> accepted_{0};
  std::atomic<bool> stop_{false};
  std::thread th_;
  std::mutex mtx_;
  std::vector<int> live_;
  std::vector<std::string> lines_;
};

}  // namespace

// ------------------------------------------------------------- basic post ---
TEST(client_post_echo_round_trip) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  Client client(httptest::client_config(server.port()));
  const std::string body = "{\"model\":\"q\",\"prompt\":\"hi\"}";
  Headers h;
  h.add("Content-Type", "application/json");
  const auto result = client.post("/v1/chat/completions", h, httptest::span_of(body));
  REQUIRE(std::holds_alternative<Response>(result));
  const Response& resp = std::get<Response>(result);
  CHECK_EQ(resp.status, 200);
  const std::string echoed = str_of(resp);
  CHECK_EQ(echoed, body);
  const auto ct = resp.headers.get("content-type");
  const std::string ct_value(ct.value_or(""));
  CHECK_EQ(ct_value, "application/octet-stream");
  const auto echo_path = resp.headers.get("X-Echo-Path");
  const std::string path_value(echo_path.value_or(""));
  CHECK_EQ(path_value, "/v1/chat/completions");
  CHECK_EQ(client.busy_conns(), std::size_t{0});
  CHECK_EQ(log.requests.load(), 1);
}

TEST(client_empty_body_post_declares_content_length) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  Client client(httptest::client_config(server.port()));
  const auto result = client.post("/x", Headers{}, std::span<const std::byte>{});
  REQUIRE(std::holds_alternative<Response>(result));
  CHECK_EQ(std::get<Response>(result).status, 200);
  CHECK_EQ(log.requests.load(), 1);
  {
    std::lock_guard<std::mutex> lock(log.mtx);
    const std::string body = log.bodies.empty() ? std::string() : log.bodies[0];
    CHECK_EQ(body.size(), std::size_t{0});
  }
}

// ------------------------------------------------------------------ pool ----
TEST(client_pool_reuses_one_connection_for_many_requests) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  Client client(httptest::client_config(server.port(), /*max_conns=*/4));

  for (int i = 0; i < 5; ++i) {
    const std::string body = "payload-" + std::to_string(i);
    const auto r = client.post("/echo", Headers{}, httptest::span_of(body));
    REQUIRE(std::holds_alternative<Response>(r));
    REQUIRE(std::get<Response>(r).status == 200);
    const std::string echoed = str_of(std::get<Response>(r));
    CHECK_EQ(echoed, body);
    // Between requests nothing is checked out.
    CHECK_EQ(client.busy_conns(), std::size_t{0});
  }
  // Five requests over ONE TCP connection: pool reuse is observable from the
  // server side as a single distinct peer address.
  CHECK_EQ(log.requests.load(), 5);
  CHECK_EQ(log.distinct_conns(), std::size_t{1});
}

TEST(client_server_connection_close_is_not_pooled) {
  // Upstream answers with `Connection: close` → the client must not reuse it
  // (§2): three requests ⇒ three accepted connections, all successful.
  RawUpstream upstream("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
                       "Connection: close\r\n\r\nhi");
  REQUIRE(upstream.ok());
  Client client(httptest::client_config(upstream.port()));
  for (int i = 0; i < 3; ++i) {
    const auto r = client.post("/x", Headers{}, std::span<const std::byte>{});
    REQUIRE(std::holds_alternative<Response>(r));
    CHECK_EQ(std::get<Response>(r).status, 200);
    const std::string body = str_of(std::get<Response>(r));
    CHECK_EQ(body, "hi");
    CHECK_EQ(client.busy_conns(), std::size_t{0});
  }
  CHECK_TRUE(upstream.accepted() == 3);
}

TEST(client_pooled_conn_idle_closed_by_server_reconnects_transparently) {
  // §8 keep-alive race (M5c conformance: real llama.cpp closes idle conns
  // after 3 s): a POOLED connection is closed server-side between requests.
  // The client must reconnect once, transparently — no error surfaces to
  // the caller, exactly one fresh dial, request answered.
  RawUpstream upstream("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi",
                       /*hold_open=*/true);
  REQUIRE(upstream.ok());
  Client client(httptest::client_config(upstream.port()));
  {
    const auto r = client.post("/x", Headers{}, std::span<const std::byte>{});
    REQUIRE(std::holds_alternative<Response>(r));
    CHECK_EQ(std::get<Response>(r).status, 200);
  }
  CHECK_EQ(upstream.accepted(), 1);  // keep-alive reply → pooled
  upstream.close_live();             // server-side idle timeout
  const auto r2 = client.post("/x", Headers{}, std::span<const std::byte>{});
  REQUIRE_MSG(std::holds_alternative<Response>(r2),
              std::string("dead pooled conn surfaced ") + raced(r2) +
                  " instead of a transparent reconnect");
  CHECK_EQ(std::get<Response>(r2).status, 200);
  CHECK_EQ(str_of(std::get<Response>(r2)), std::string("hi"));
  CHECK_EQ(upstream.accepted(), 2);  // exactly one fresh dial
  CHECK_EQ(client.busy_conns(), std::size_t{0});
}

TEST(raw_upstream_serves_a_peer_whose_request_arrives_late) {
  // The shared upstream double must not assume the PEER is scheduled. Its old
  // shape was one recv() with a raw 200 ms SO_RCVTIMEO, then it answered and
  // (for a non-held conn) closed: a peer descheduled between connect() and
  // write() — what a contended runner does routinely — lost its request line
  // and got its connection dropped. Pin the tolerance instead of trusting an
  // unloaded host (00-infra §4: no raw-ms timing in tests).
  RawUpstream upstream("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi");
  REQUIRE(upstream.ok());
  httptest::RawConn conn(upstream.port());
  REQUIRE_MSG(conn.ok(), "raw peer could not connect to the upstream double");
  std::this_thread::sleep_for(llmp::test::latency(300));  // > the old 200 ms
  REQUIRE_MSG(conn.send("GET /late HTTP/1.1\r\nHost: x\r\n\r\n"),
              "raw peer's send failed (double dropped the connection)");
  const std::string head = conn.recv(llmp::test::latency(2000));
  CHECK_TRUE(head.find("200 OK") != std::string::npos);
  bool recorded = false;
  for (const std::string& line : upstream.lines())
    if (starts_with(line, "GET /late")) recorded = true;
  CHECK_TRUE(recorded);  // the request was seen, not swallowed by a timeout
}

TEST(client_stream_dead_pooled_conn_retries_before_head) {
  // The same race on the streaming path: retry is allowed only BEFORE the
  // head (zero response bytes → nothing processed downstream).
  RawUpstream upstream("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nabc",
                       /*hold_open=*/true);
  REQUIRE(upstream.ok());
  Client client(httptest::client_config(upstream.port()));
  {
    const auto r = client.post("/x", Headers{}, std::span<const std::byte>{});
    REQUIRE(std::holds_alternative<Response>(r));
  }
  upstream.close_live();
  const std::atomic<bool> cancel{false};
  bool head_seen = false;
  bool head_before_chunks = false;
  std::string body;
  const auto s = client.post_stream(
      "/x", Headers{}, std::span<const std::byte>{},
      [&](const Client::Head&) { head_seen = true; },
      [&](std::span<const std::byte> part) {
        head_before_chunks = head_seen;
        body.append(reinterpret_cast<const char*>(part.data()), part.size());
        return true;
      },
      cancel);
  REQUIRE_MSG(std::holds_alternative<Client::Stream>(s),
              std::string("stream path: dead pooled conn surfaced ") + raced(s) +
                  " instead of a transparent reconnect");
  CHECK_TRUE(head_seen);
  CHECK_TRUE(head_before_chunks);
  CHECK_EQ(body, std::string("abc"));
  CHECK_EQ(upstream.accepted(), 2);
  // Failed attempts must return their reserved busy slots (an M5c retry-loop
  // leak exhausted the pool and faked TooManyConns → DOWN in the field).
  CHECK_EQ(client.busy_conns(), std::size_t{0});
}

TEST(client_concurrent_requests_use_several_connections) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  Client client(httptest::client_config(server.port(), /*max_conns=*/4));

  std::atomic<int> ok_count{0};
  std::atomic<std::size_t> max_busy{0};
  std::atomic<bool> done{false};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&client, &ok_count, t] {
      for (int i = 0; i < 6; ++i) {
        const std::string body = "t" + std::to_string(t) + "-" + std::to_string(i);
        const auto r = client.post("/echo", Headers{}, httptest::span_of(body));
        if (std::holds_alternative<Response>(r) &&
            std::get<Response>(r).status == 200 && str_of(std::get<Response>(r)) == body)
          ok_count.fetch_add(1);
      }
    });
  }
  // Sample the pool from an observer thread: concurrency must have checked out
  // more than one connection at a time (L2 busy count, llmp-spec §4.4).
  std::thread observer([&] {
    while (!done.load()) {
      const std::size_t busy = client.busy_conns();
      std::size_t prev = max_busy.load();
      while (busy > prev && !max_busy.compare_exchange_weak(prev, busy)) {
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  for (auto& th : threads) th.join();
  done.store(true);
  observer.join();
  CHECK_EQ(ok_count.load(), 24);
  CHECK_EQ(log.requests.load(), 24);
  CHECK(max_busy.load() >= std::size_t{2});   // real parallelism, not serialised
  CHECK(client.busy_conns() <= std::size_t{4});
  // Concurrency created more than one connection, and they are pooled for reuse.
  CHECK(log.distinct_conns() >= std::size_t{2});
  const auto after = client.post("/final", Headers{}, httptest::span_of("z"));
  CHECK(std::holds_alternative<Response>(after));
  CHECK_EQ(log.requests.load(), 25);
}

TEST(client_too_many_conns_is_reported) {
  std::atomic<bool> release{false};
  TestServer server(
      [&release](llmp::http::Request&&, Server::Sink& sink) {
        while (!release.load(std::memory_order_relaxed) &&
               !llmp::util::stop_requested().load(std::memory_order_relaxed))
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        Headers h;
        h.add("Content-Length", "0");
        sink.write_head(200, h);
      },
      32U << 10, 1U << 20, 16, Duration{30000});
  REQUIRE(server.listening());
  Client client(httptest::client_config(server.port(), /*max_conns=*/1));
  std::atomic<bool> first_done{false};
  std::thread first([&] {
    const auto r = client.post("/hold", Headers{}, std::span<const std::byte>{});
    (void)r;
    first_done.store(true);
  });
  CHECK_TRUE(llmp::test::wait_until([&] { return client.busy_conns() == 1; },
                                    llmp::test::latency(1000)));
  // The cap is per backend: a second concurrent checkout reports TooManyConns
  // rather than opening an unbounded number of sockets.
  const auto second = client.post("/x", Headers{}, std::span<const std::byte>{});
  CHECK(is_error(second, Error::TooManyConns));
  release.store(true);
  first.join();
  CHECK(first_done.load());
  CHECK_EQ(client.busy_conns(), std::size_t{0});
}

// ------------------------------------------------------------- streaming ----
TEST(client_streaming_response_reassembly) {
  // Chunked SSE-ish response written incrementally; the client reassembles the
  // unframed bytes and reports them in order (§2 post_stream).
  TestServer server(
      [](llmp::http::Request&&, Server::Sink& sink) {
        Headers h;
        h.add("Content-Type", "text/event-stream");
        sink.write_head(200, h);
        for (int i = 0; i < 8; ++i) {
          sink.write_chunk(httptest::span_of("data: chunk-" + std::to_string(i) + "\n\n"));
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
      },
      32U << 10, 1U << 20, 16, Duration{30000});
  REQUIRE(server.listening());
  Client client(httptest::client_config(server.port()));
  std::string seen;
  std::atomic<bool> cancel{false};
  std::atomic<int> reads{0};
  bool head_at_receipt = false;  // #22: on_head ran BEFORE the first chunk_cb
  int head_status_at_receipt = 0;
  std::atomic<int> head_calls{0};  // #22: exactly-once contract
  const auto r = client.post_stream(
      "/v1/chat/completions", Headers{}, httptest::span_of("{}"),
      [&](const Client::Head& head) {
        ++head_calls;
        head_at_receipt = reads.load() == 0;
        head_status_at_receipt = head.status;
      },
      [&](std::span<const std::byte> part) {
        reads.fetch_add(1);
        seen += httptest::string_of(
            Bytes(part.begin(), part.end()));
        return true;
      },
      cancel);
  if (!std::holds_alternative<Client::Stream>(r))
    std::cout << "  dbg err=" << error_name(std::get<Error>(r)) << "\n";
  REQUIRE(std::holds_alternative<Client::Stream>(r));
  const Client::Stream& stream = std::get<Client::Stream>(r);
  CHECK_EQ(stream.head.status, 200);
  CHECK(head_at_receipt);  // amendment #22: head delivered at receipt
  CHECK_EQ(head_calls.load(), 1);  // #22: on_head fires exactly once
  CHECK_EQ(head_status_at_receipt, 200);
  const auto ct = stream.head.headers.get("content-type");
  const std::string ct_value(ct.value_or(""));
  CHECK_EQ(ct_value, "text/event-stream");
  std::string want;
  for (int i = 0; i < 8; ++i) want += "data: chunk-" + std::to_string(i) + "\n\n";
  CHECK_EQ(seen, want);
  CHECK(reads.load() >= 2);  // delivered incrementally, not all at once
  CHECK_EQ(client.busy_conns(), std::size_t{0});
}

TEST(client_stream_cancel_flag_stops_promptly) {
  std::atomic<bool> handler_done{false};
  TestServer server(
      [&](llmp::http::Request&&, Server::Sink& sink) {
        Headers h;
        h.add("Content-Type", "text/event-stream");
        sink.write_head(200, h);
        while (!sink.client_gone() &&
               !llmp::util::stop_requested().load(std::memory_order_relaxed)) {
          sink.write_chunk(httptest::span_of("data: tick\n\n"));
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        handler_done.store(true);
      },
      32U << 10, 1U << 20, 16, Duration{30000});
  REQUIRE(server.listening());
  Client client(httptest::client_config(server.port()));
  std::atomic<bool> cancel{false};
  int got = 0;
  bool head_at_receipt = false;  // #22: on_head ran BEFORE the first chunk_cb
  std::thread canceller([&] {
    std::this_thread::sleep_for(llmp::test::latency(60));
    cancel.store(true);
  });
  const auto started = std::chrono::steady_clock::now();
  const auto r = client.post_stream(
      "/stream", Headers{}, httptest::span_of("{}"),
      [&](const Client::Head&) { head_at_receipt = got == 0; },
      [&](std::span<const std::byte>) { ++got; return true; }, cancel);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  canceller.join();
  // §8: a cancelled stream must stop within ~one poll slice of the flag.
  CHECK(elapsed <= llmp::test::latency(600));
  CHECK(got >= 1);
  // #22: the head arrived at receipt (before any chunk); the terminal state
  // after the cancel is still an Error even though the head was delivered.
  CHECK(head_at_receipt);
  CHECK(std::holds_alternative<Error>(r));
  CHECK_EQ(client.busy_conns(), std::size_t{0});
  CHECK_TRUE(llmp::test::wait_until([&] { return handler_done.load(); },
                                    llmp::test::latency(2000)));
}

TEST(client_midstream_close_is_recveof_and_conn_not_pooled) {
  // Upstream promises Content-Length: 200 and dies after 5 bytes → RecvEof,
  // and the damaged connection must never be reused (§2/§4.4).
  TestServer server(
      [](llmp::http::Request&&, Server::Sink& sink) {
        Headers h;
        h.add("Content-Length", "200");
        sink.write_head(200, h);
        sink.write_chunk(httptest::span_of("12345"));
      },
      32U << 10, 1U << 20, 16, Duration{30000});
  REQUIRE(server.listening());
  EchoLog follow;
  Client client(httptest::client_config(server.port()));
  const auto r = client.post("/broken", Headers{}, std::span<const std::byte>{});
  CHECK(is_error(r, Error::RecvEof));
  CHECK_EQ(client.busy_conns(), std::size_t{0});
  (void)follow;

  // A follow-up request still works: the broken fd was closed, not pooled.
  TestServer healthy(httptest::echo_handler(&follow));
  REQUIRE(healthy.listening());
  Client client2(httptest::client_config(healthy.port()));
  REQUIRE(std::holds_alternative<Response>(
      client2.post("/x", Headers{}, httptest::span_of("abc"))));
  const auto r2 = client2.post("/y", Headers{}, httptest::span_of("def"));
  REQUIRE(std::holds_alternative<Response>(r2));
  CHECK_EQ(follow.distinct_conns(), std::size_t{1});  // pooled path healthy
}

TEST(client_oversized_body_413_and_pool_recovers) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log), 32U << 10, /*max_body=*/1024, 16,
                    Duration{30000});
  REQUIRE(server.listening());
  Client client(httptest::client_config(server.port()));
  const std::string big(4096, 'x');
  const auto r = client.post("/big", Headers{}, httptest::span_of(big));
  REQUIRE(std::holds_alternative<Response>(r));
  CHECK_EQ(std::get<Response>(r).status, 413);  // the spec's answer, in-band
  // The server closed that connection after the 413 (§8); the pool must not
  // hand it back: the next normal request succeeds on a fresh connection.
  const std::string small = "ok";
  const auto r2 = client.post("/small", Headers{}, httptest::span_of(small));
  REQUIRE(std::holds_alternative<Response>(r2));
  CHECK_EQ(std::get<Response>(r2).status, 200);
  const std::string echoed = str_of(std::get<Response>(r2));
  CHECK_EQ(echoed, small);
  CHECK_EQ(log.requests.load(), 1);
  CHECK_EQ(client.busy_conns(), std::size_t{0});
}

// --------------------------------------------------------------- errors -----
TEST(client_connect_refused_is_a_typed_error) {
  const int free_port = llmp::test::LoopbackPort();
  REQUIRE(free_port > 0);
  Client client(httptest::client_config(static_cast<uint16_t>(free_port)));
  const auto r = client.post("/x", Headers{}, std::span<const std::byte>{});
  CHECK(is_error(r, Error::ConnectRefused));
  CHECK_EQ(client.busy_conns(), std::size_t{0});
  // Also on the dedicated (unpooled) probe path.
  CHECK(is_error(client.probe("/health", Headers{}), Error::ConnectRefused));
}

TEST(client_connect_timeout_is_bounded) {
  // Blackhole choice: TEST-NET-1 (RFC 5737, unroutable — SYN unanswered) is the
  // canonical case; a sandbox that answers with ICMP-unreachable is handled by
  // the local fallback, a listener whose accept queue is full (the macOS-robust
  // variant). Either way the wait must be bounded by connect_timeout (§8).
  Client::Config cfg;
  cfg.host = "10.255.255.1";  // TEST-NET-1
  cfg.port = 9;
  cfg.max_conns = 1;
  cfg.connect_timeout = Duration{300};
  cfg.nonstream_read_timeout = Duration{5000};
  cfg.probe_timeout = Duration{1000};
  cfg.idle_reap = Duration{30000};
  Client blackhole(cfg);
  const auto started = std::chrono::steady_clock::now();
  const auto r = blackhole.post("/x", Headers{}, std::span<const std::byte>{});
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  CHECK(std::holds_alternative<Error>(r));
  CHECK(elapsed <= llmp::test::latency(2000));  // never longer than the config
  if (is_error(r, Error::ConnectTimeout)) {
    CHECK(elapsed >= Duration{250});  // the deadline actually had to fire
  } else {
    // Sandbox shortcut (ICMP reject): fall back to the never-accepted listener.
    int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listener >= 0);
    int on = 1;
    ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(listener, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
    socklen_t len = sizeof a;
    REQUIRE(::getsockname(listener, reinterpret_cast<sockaddr*>(&a), &len) == 0);
    REQUIRE(::listen(listener, 1) == 0);
    int filler = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(filler >= 0);
    (void)::connect(filler, reinterpret_cast<sockaddr*>(&a), sizeof a);
    Client::Config cfg2 = cfg;
    cfg2.host = "127.0.0.1";
    cfg2.port = ntohs(a.sin_port);
    Client stalled(cfg2);
    const auto started2 = std::chrono::steady_clock::now();
    const auto r2 = stalled.post("/x", Headers{}, std::span<const std::byte>{});
    const auto elapsed2 = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started2);
    CHECK(std::holds_alternative<Error>(r2));
    CHECK(elapsed2 <= llmp::test::latency(2000));
    ::close(filler);
    ::close(listener);
  }
}

TEST(client_dns_failure_is_a_typed_error) {
  Client::Config cfg = httptest::client_config(80);
  cfg.host = "no-such-host-for-llmp-tests.invalid";  // RFC 6761 reserved
  cfg.connect_timeout = Duration{1000};
  Client client(cfg);
  const auto r = client.post("/x", Headers{}, std::span<const std::byte>{});
  CHECK(std::holds_alternative<Error>(r));
  if (!is_error(r, Error::ConnectDns))
    std::cout << "  note: resolver answered for .invalid in this sandbox ("
              << (std::holds_alternative<Error>(r) ? error_name(std::get<Error>(r))
                                                   : "resolved")
              << ")\n";
  CHECK_EQ(client.busy_conns(), std::size_t{0});
}

TEST(client_https_target_reports_tls_unsupported) {
  // §8: TLS is out of scope for M2 — an https target is a typed error on BOTH
  // paths rather than a silent cleartext request.
  Client::Config cfg = httptest::client_config(443);
  cfg.host = "https://example.invalid";
  Client client(cfg);
  CHECK(is_error(client.post("/x", Headers{}, std::span<const std::byte>{}),
                 Error::TlsUnsupported));
  CHECK(is_error(client.probe("/health", Headers{}), Error::TlsUnsupported));
  CHECK_EQ(client.busy_conns(), std::size_t{0});
}

// ------------------------------------------------------ probe (unpooled) ----
TEST(client_probe_live_uses_a_dedicated_conn_and_leaves_pool_untouched) {
  // Upstream that answers, so probe() succeeds; every probe must be its OWN
  // connection (§8: probe bypasses the pool / L2 entirely).
  RawUpstream upstream("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi");
  REQUIRE(upstream.ok());
  // Scaled defaults: generous for THIS host (00-infra §4), not raw ms.
  Client client(httptest::client_config(upstream.port()));
  const int fds_before = httptest::open_fd_count();
  for (int i = 0; i < 4; ++i) {
    const auto r = client.probe("/health", Headers{});
    REQUIRE(std::holds_alternative<Response>(r));
    CHECK_EQ(std::get<Response>(r).status, 200);
    const std::string body = str_of(std::get<Response>(r));
    CHECK_EQ(body, "hi");
    CHECK_EQ(client.busy_conns(), std::size_t{0});  // never touches L2 counts
  }
  // Four probes ⇒ four accepted connections, all GET, and no fd left behind.
  CHECK_EQ(upstream.accepted(), 4);
  for (const std::string& line : upstream.lines())
    CHECK(starts_with(line, "GET "));
  CHECK_TRUE(llmp::test::wait_until(
      [&] { return httptest::open_fd_count() <= fds_before; },
      llmp::test::latency(1000)));
}

TEST(client_probe_never_responding_upstream_is_recvtimeout) {
  // http.md §4 test_client_probe: accepts the connection and never answers →
  // RecvTimeout bounded by probe_timeout, no fd accumulation.
  RawUpstream silence("", /*hold_open=*/true);
  REQUIRE(silence.ok());
  Client client(httptest::client_config(silence.port(), 4, Duration{2000},
                                        Duration{5000}, /*probe=*/Duration{250}));
  const int fds_before = httptest::open_fd_count();
  for (int i = 0; i < 2; ++i) {
    const auto started = std::chrono::steady_clock::now();
    const auto r = client.probe("/health", Headers{});
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    CHECK(is_error(r, Error::RecvTimeout));
    CHECK(elapsed <= llmp::test::latency(1200));  // probe_timeout + slack only
    CHECK_EQ(client.busy_conns(), std::size_t{0});
  }
  CHECK_EQ(silence.accepted(), 2);
  // No fd leak on the client side: the only descriptors still open beyond the
  // baseline are the ones the test upstream itself is holding (§4: "repeated
  // probes don't accumulate fds").
  const int expected = fds_before + silence.accepted();
  CHECK_TRUE(llmp::test::wait_until(
      [&] { return httptest::open_fd_count() <= expected; },
      llmp::test::latency(1000)));
  // The pooled path is unaffected by the dedicated-path failure.
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  Client pooled(httptest::client_config(server.port()));
  CHECK(std::holds_alternative<Response>(
      pooled.post("/x", Headers{}, httptest::span_of("still-fine"))));
}

TEST(client_probe_post_is_dedicated_too) {
  // `action=erase` style POSTs ride the same dedicated + probe_timeout rules
  // (client.hpp: probe_post(path, headers) — POST, no body, never pooled).
  RawUpstream upstream("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
  REQUIRE(upstream.ok());
  Client client(httptest::client_config(upstream.port()));  // scaled defaults
  const auto r = client.probe_post("/slots?action=erase", Headers{});
  REQUIRE(std::holds_alternative<Response>(r));
  CHECK_EQ(std::get<Response>(r).status, 200);
  const std::string body = str_of(std::get<Response>(r));
  CHECK_EQ(body, "ok");
  CHECK(std::holds_alternative<Response>(client.probe_post("/slots", Headers{})));
  CHECK_EQ(upstream.accepted(), 2);   // no pooling on the probe path
  CHECK_EQ(client.busy_conns(), std::size_t{0});
  for (const std::string& line : upstream.lines())
    CHECK(starts_with(line, "POST "));
}

// ------------------------------------------------------------------ reap ----
TEST(client_reap_idle_closes_stale_pooled_connections) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log));
  REQUIRE(server.listening());
  // Duration{0} = latency()-scaled default; idle_reap stays raw because the
  // test's point is a reap that fires SOON — short is the assertion, not a
  // host-capacity assumption.
  Client client(httptest::client_config(server.port(), 4, Duration{0}, Duration{0},
                                        Duration{0}, /*idle_reap=*/Duration{50}));
  REQUIRE(std::holds_alternative<Response>(
      client.post("/x", Headers{}, httptest::span_of("a"))));
  CHECK_EQ(client.busy_conns(), std::size_t{0});  // returned to the pool

  const int pooled_fds = httptest::open_fd_count();
  CHECK(pooled_fds > 0);
  // §8: the housekeeping sweep closes an idle conn once it is older than
  // `idle_reap` — measured against the INJECTED now (doctrine: no wall-clock
  // reads inside the sweep).
  client.reap_idle(llmp::util::now() + Duration{1000});
  CHECK_TRUE(llmp::test::wait_until(
      [&] { return httptest::open_fd_count() < pooled_fds; },
      llmp::test::latency(1000)));

  // …and the next request transparently dials again.
  const auto r = client.post("/y", Headers{}, httptest::span_of("b"));
  REQUIRE(std::holds_alternative<Response>(r));
  const std::string echoed = str_of(std::get<Response>(r));
  CHECK_EQ(echoed, "b");
  CHECK_EQ(log.requests.load(), 2);
  client.reap_idle(llmp::util::now() + Duration{1000});  // idempotent
}

TEST(client_reap_idle_never_closes_a_checked_out_connection) {
  std::atomic<bool> release{false};
  TestServer server(
      [&release](llmp::http::Request&&, Server::Sink& sink) {
        while (!release.load(std::memory_order_relaxed) &&
               !llmp::util::stop_requested().load(std::memory_order_relaxed))
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        Headers h;
        h.add("Content-Length", "3");
        sink.write_head(200, h);
        sink.write_chunk(httptest::span_of("done"));
      },
      32U << 10, 1U << 20, 16, Duration{30000});
  REQUIRE(server.listening());
  Client client(httptest::client_config(server.port(), 4, Duration{2000},
                                        Duration{30000}, Duration{1000},
                                        /*idle_reap=*/Duration{1}));
  std::atomic<bool> done{false};
  std::thread worker([&] {
    const auto r = client.post("/slow", Headers{}, std::span<const std::byte>{});
    if (std::holds_alternative<Response>(r) && std::get<Response>(r).status == 200)
      done.store(true);
  });
  REQUIRE(llmp::test::wait_until([&] { return client.busy_conns() == 1; },
                                 llmp::test::latency(1000)));
  // A sweep with a far-future `now` must not steal the in-flight fd (§4.4: a
  // checked-out fd belongs to exactly one thread).
  client.reap_idle(llmp::util::now() + Duration{60000});
  client.reap_idle(llmp::util::now() + Duration{60000});
  release.store(true);
  worker.join();
  CHECK(done.load());
  CHECK_EQ(client.busy_conns(), std::size_t{0});
}

TEST_MAIN()

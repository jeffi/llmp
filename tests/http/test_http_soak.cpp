// M2 soak smoke (http.md §4 test_soak_smoke, sized down for the default ctest
// run: ~2 000 loopback requests, mixed framings, one ~1 MiB body, run in well
// under 15 s — and it runs under ASan). Full 100×1000 soak lands with M4.
#include <llmp/test/test.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <llmp/http/client.hpp>
#include <llmp/http/server.hpp>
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
using llmp::http::Request;
using llmp::http::Response;

namespace {

constexpr int kPoolThreads = 8;
constexpr int kPoolReqs = 200;      // per thread → 1600
constexpr int kRawConns = 24;       // chunked request bodies → 24
constexpr int kStreamReqs = 60;     // chunked responses
constexpr int kJunkReqs = 24;       // malformed → 4xx/clean-close (never reach
                                    // the handler; full volume lands with M4)
constexpr std::size_t kBigBody = 1U << 20;

// Deterministic pseudo-random payload (no <random>: same bytes every run, so a
// byte-exactness failure reproduces).
std::string payload(std::size_t n, std::uint32_t seed) {
  std::string s(n, '\0');
  std::uint32_t x = seed * 2654435761U + 1U;
  for (std::size_t i = 0; i < n; ++i) {
    x ^= x << 13U;
    x ^= x >> 17U;
    x ^= x << 5U;
    s[i] = static_cast<char>(' ' + (x % 90U));
  }
  return s;
}

}  // namespace

TEST(soak_mixed_traffic_is_clean) {
  const auto started = std::chrono::steady_clock::now();
  const int base_threads = httptest::baseline_thread_count();
  const int base_fds = httptest::open_fd_count();

  EchoLog log;
  TestServer server(httptest::echo_handler(&log), 32U << 10,
                    /*max_body=*/kBigBody * 2, /*max_conns=*/64, Duration{30000});
  REQUIRE(server.listening());

  std::atomic<long> failures{0};
  std::atomic<long> delivered{0};

  // (1) pooled client: 8 threads × 200 keep-alive posts, mixed payload sizes.
  // optional<> so the pool's fds are released deterministically (by reset)
  // before the final fd-leak assertion, not by end-of-test destruction.
  std::optional<Client> client{httptest::client_config(server.port(), /*max_conns=*/8,
                                                        Duration{2000}, Duration{10000},
                                                        Duration{2000}, Duration{30000})};
  std::vector<std::thread> threads;
  for (int t = 0; t < kPoolThreads; ++t) {
    threads.emplace_back([&, t] {
      long local_bad = 0;
      for (int i = 0; i < kPoolReqs; ++i) {
        const std::string body = payload(static_cast<std::size_t>(1 + (i * 37) % 2048),
                                         static_cast<std::uint32_t>(t * 1000 + i));
        const auto r = client->post("/echo", Headers{}, httptest::span_of(body));
        if (!std::holds_alternative<Response>(r)) {
          ++local_bad;
          continue;
        }
        const Response& resp = std::get<Response>(r);
        if (resp.status != 200 || httptest::string_of(resp.body) != body) ++local_bad;
      }
      // Reported, never CHECKed: the testkit's counters are per thread.
      failures.fetch_add(local_bad);
      delivered.fetch_add(kPoolReqs - local_bad);  // handler-visible successes
    });
  }
  for (auto& th : threads) th.join();
  CHECK_EQ(client->busy_conns(), std::size_t{0});

  // (2) one ~1 MiB body round-trip, byte-exact both directions.
  {
    const std::string big = payload(kBigBody, 7);
    const auto r = client->post("/big", Headers{}, httptest::span_of(big));
    REQUIRE(std::holds_alternative<Response>(r));
    CHECK_EQ(std::get<Response>(r).status, 200);
    const std::string echoed = httptest::string_of(std::get<Response>(r).body);
    CHECK_EQ(echoed.size(), kBigBody);
    CHECK(echoed == big);
    delivered.fetch_add(1);
  }

  // (3) raw connections pushing chunked request bodies.
  {
    std::vector<std::thread> raw_threads;
    for (int c = 0; c < kRawConns; ++c) {
      raw_threads.emplace_back([&, c] {
        long local_bad = 0;
        RawConn conn(server.port());
        if (!conn.ok()) {
          failures.fetch_add(1);
          return;
        }
        for (int i = 0; i < 4; ++i) {
          const std::string body = payload(64 + static_cast<std::size_t>(i) * 91,
                                           static_cast<std::uint32_t>(c * 31 + i));
          std::string wire =
              httptest::request_text("POST", "/chunked", {}, "Transfer-Encoding: chunked");
          // Two chunks, so the decoder sees a boundary inside the body.
          const std::size_t half = body.size() / 2;
          wire += httptest::hex_size(half) + "\r\n" + body.substr(0, half) + "\r\n";
          wire += httptest::hex_size(body.size() - half) + "\r\n" +
                  body.substr(half) + "\r\n0\r\n\r\n";
          if (!conn.send(wire)) {
            local_bad += 4 - i;
            break;
          }
          std::string head = conn.recv_until("\r\n\r\n", llmp::test::latency(3000));
          const std::size_t sep = head.find("\r\n\r\n");
          if (head.compare(0, 12, "HTTP/1.1 200") != 0 || sep == std::string::npos) {
            local_bad += 4 - i;
            break;
          }
          std::string got = head.substr(sep + 4);
          while (got.size() < body.size()) {
            const std::string more = conn.recv(llmp::test::latency(3000));
            if (more.empty()) break;
            got += more;
          }
          if (got != body) local_bad += 4 - i;
        }
        failures.fetch_add(local_bad);
        delivered.fetch_add(4 - local_bad);  // handler-visible successes on conn
      });
    }
    for (auto& th : raw_threads) th.join();
  }

  // (4) chunked streaming responses through the pooled client.
  {
    EchoLog stream_log;
    TestServer sstream_server(
        [&stream_log](Request&& /*req*/, Server::Sink& sink) {
          stream_log.requests.fetch_add(1);
          Headers h;
          h.add("Content-Type", "text/event-stream");
          sink.write_head(200, h);  // no Content-Length → server chunk-encodes
          for (int k = 0; k < 4; ++k)
            sink.write_chunk(
                httptest::span_of("data: " + std::string(static_cast<std::size_t>(k), 'x') + "\n\n"));
        },
        32U << 10, 1U << 20, 16, Duration{30000});
    REQUIRE(sstream_server.listening());
    Client sclient(httptest::client_config(sstream_server.port(), 4));
    std::atomic<bool> cancel{false};
    long local_bad = 0;
    for (int i = 0; i < kStreamReqs; ++i) {
      std::string got;
      long chunk_reads = 0;
      bool head_at_receipt = false;  // #22: on_head ran BEFORE the first chunk_cb
      int head_status = 0;
      const auto r = sclient.post_stream(
          "/stream", Headers{}, httptest::span_of("{}"),
          [&](const Client::Head& head) {
            head_at_receipt = chunk_reads == 0;  // strictly first
            head_status = head.status;
          },
          [&](std::span<const std::byte> part) {
            ++chunk_reads;
            got += httptest::string_of(Bytes(part.begin(), part.end()));
            return true;
          },
          cancel);
      const auto* stream = std::get_if<Client::Stream>(&r);
      if (stream == nullptr) {
        ++local_bad;
        continue;
      }
      if (stream->head.status != 200) ++local_bad;
      // #22: head delivered at receipt (before any chunk), same head as the
      // terminal Stream return.
      if (!head_at_receipt || head_status != 200) ++local_bad;
      std::string want;
      for (int k = 0; k < 4; ++k)
        want += "data: " + std::string(static_cast<std::size_t>(k), 'x') + "\n\n";
      if (got != want) ++local_bad;
    }
    failures.fetch_add(local_bad);
    CHECK_EQ(stream_log.requests.load(), kStreamReqs);
    CHECK_EQ(sclient.busy_conns(), std::size_t{0});
    sstream_server.stop();
  }
  // (5) malformed requests: server answers 400 or closes cleanly (never
  // hangs, never reaches the handler), and still serves valid traffic after.
  {
    const char* junk[] = {
        "GARBAGE\r\n\r\n",
        "GET / HTTP/2.0\r\n\r\n",
        "POST /x HTTP/1.1\r\nContent-Length: abc\r\n\r\n",
        "POST /x HTTP/1.1\r\nContent-Length: 50\r\n\r\nshort",
        "GET /x HTTP/1.1\r\nheaderline-without-colon\r\n\r\n",
        "\r\n\r\n",
        "GET /a\001b HTTP/1.1\r\n\r\n",
        "POST /x HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n",
    };
    long local_bad = 0;
    for (int i = 0; i < kJunkReqs; ++i) {
      RawConn conn(server.port());
      if (!conn.ok()) {
        ++local_bad;
        continue;
      }
      const std::string j = junk[static_cast<std::size_t>(i) % (sizeof junk / sizeof* junk)];
      conn.send(j);
      // Legal outcomes: a 4xx status line, OR silence (server correctly
      // waiting for input a truncated request never sent — it must not
      // guess). Illegal: 2xx/5xx answers and handler leakage.
      const std::string got = conn.recv_until("\r\n\r\n", llmp::test::latency(150));
      if (!got.empty()) {
        const bool rejected = got.compare(0, 9, "HTTP/1.1 ") == 0 &&
                              got.size() >= 12 && got[9] == '4';
        if (!rejected) ++local_bad;
      }
    }
    failures.fetch_add(local_bad);
    CHECK_EQ(log.requests.load(), delivered.load());  // no junk reached handler
    // Server still healthy after the garbage storm:
    const std::string body = "post-junk-ok";
    const auto r = client->post("/after-junk", Headers{}, httptest::span_of(body));
    const Response* ok = std::get_if<Response>(&r);
    CHECK(ok != nullptr);
    if (ok != nullptr) {
      CHECK_EQ(ok->status, 200);
      CHECK_EQ(httptest::string_of(ok->body), body);
      delivered.fetch_add(1);
    }
  }

  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);

  CHECK_EQ(failures.load(), 0);
  CHECK_EQ(log.requests.load(), delivered.load());
  CHECK(elapsed <= llmp::test::latency(6000));  // soak smoke, not a stress run
  CHECK_EQ(client->busy_conns(), std::size_t{0});

  client.reset();  // ~Client closes pooled fds deterministically (M2)
  server.stop();
  CHECK_EQ(server.active(), 0);
  CHECK_TRUE(llmp::test::wait_until(
      [&] { return httptest::live_thread_count() <= base_threads; },
      llmp::test::latency(2000)));
  CHECK_TRUE(llmp::test::wait_until(
      [&] { return httptest::open_fd_count() <= base_fds; },
      llmp::test::latency(2000)));
}

TEST_MAIN()

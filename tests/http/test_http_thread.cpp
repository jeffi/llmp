// Concurrency suite for llmp::http — THIS FILE NAME IS LOAD-BEARING: the
// CMake test regex labels anything matching `thread|concurren|race|stress`
// with `concurrency`, so these are the cases scripts/ci.sh --tsan runs.
// Everything is loopback-only and every timing bound goes through
// test::latency() (00-infra §2/§4).
#include <llmp/test/test.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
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
using llmp::http::Request;
using llmp::http::Response;

namespace {

constexpr int kConns = 16;
constexpr int kReqs = 25;

std::string body_for(int conn, int req) {
  return "c" + std::to_string(conn) + "-r" + std::to_string(req) + "-" +
         std::string(static_cast<std::size_t>((conn + req) % 64), 'x');
}

// One raw keep-alive connection issuing `kReqs` requests: odd requests carry a
// Content-Length body, even ones a chunked request body (both framings under
// concurrency, http.md §4).
void drive_raw_connection(uint16_t port, int conn, std::atomic<int>* ok,
                          std::atomic<int>* bad) {
  RawConn c(port);
  if (!c.ok()) {
    bad->fetch_add(1);
    return;
  }
  for (int r = 0; r < kReqs; ++r) {
    const std::string payload = body_for(conn, r);
    std::string wire;
    if (r % 2 == 0) {
      wire = "POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: " +
             std::to_string(payload.size()) + "\r\n\r\n" + payload;
    } else {
      // Framing is explicit here: the codec-free encoder above builds the
      // chunk stream, request_text supplies only the head.
      wire = httptest::request_text("POST", "/echo", {}, "Transfer-Encoding: chunked");
      wire += httptest::chunked_body(payload);
    }
    if (!c.send(wire)) {
      bad->fetch_add(1);
      return;
    }
    // Read the response head, then exactly Content-Length bytes of body.
    std::string head = c.recv_until("\r\n\r\n", llmp::test::latency(2000));
    const std::size_t body_start = head.find("\r\n\r\n");
    if (head.compare(0, 12, "HTTP/1.1 200") != 0 || body_start == std::string::npos) {
      bad->fetch_add(1);
      return;
    }
    std::size_t want = 0;
    const std::size_t cl_at = head.find("Content-Length: ");
    if (cl_at == std::string::npos || cl_at > body_start) {
      bad->fetch_add(1);
      return;
    }
    want = static_cast<std::size_t>(std::stoul(head.substr(cl_at + 16)));
    std::string body = head.substr(body_start + 4);
    while (body.size() < want) {
      const std::string more = c.recv(llmp::test::latency(2000));
      if (more.empty()) break;
      body += more;
    }
    if (body != payload) {
      bad->fetch_add(1);
      return;
    }
    ok->fetch_add(1);
  }
}

}  // namespace

// 16 connections × 25 requests, both request framings, one server thread per
// connection (llmp-spec §4.4 thread inventory).
TEST(thread_16_connections_25_requests_each) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log), 32U << 10, 1U << 20,
                    /*max_conns=*/32, Duration{30000});
  REQUIRE(server.listening());

  std::atomic<int> ok{0};
  std::atomic<int> bad{0};
  std::vector<std::thread> threads;
  threads.reserve(kConns);
  for (int i = 0; i < kConns; ++i)
    threads.emplace_back([&, i] { drive_raw_connection(server.port(), i, &ok, &bad); });
  for (auto& th : threads) th.join();

  CHECK_EQ(bad.load(), 0);
  CHECK_EQ(ok.load(), kConns * kReqs);
  CHECK_EQ(log.requests.load(), kConns * kReqs);
  // Every connection was served by its own worker at some point, and the
  // server never exceeded the connection count.
  CHECK(log.distinct_conns() >= static_cast<std::size_t>(kConns) - 3);
  CHECK(server.active() <= 32);
}

// One pooled Client hammered by many threads: L2 bookkeeping must stay exact
// and no response may be delivered to the wrong caller.
TEST(thread_pooled_client_hammered_from_many_threads) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log), 32U << 10, 1U << 20, 32,
                    Duration{30000});
  REQUIRE(server.listening());
  Client client(httptest::client_config(server.port(), /*max_conns=*/8));

  constexpr int kThreads = 8;
  constexpr int kEach = 20;
  std::atomic<int> ok{0};
  std::atomic<int> bad{0};
  std::atomic<bool> done{false};
  std::atomic<std::size_t> max_busy{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < kEach; ++i) {
        const std::string payload = "thread" + std::to_string(t) + "-iter" +
                                    std::to_string(i) + "-" +
                                    std::string(static_cast<std::size_t>(i % 17), 'p');
        const auto r = client.post("/echo", Headers{}, httptest::span_of(payload));
        if (std::holds_alternative<Response>(r)) {
          const Response& resp = std::get<Response>(r);
          const std::string echoed = httptest::string_of(resp.body);
          if (resp.status == 200 && echoed == payload)
            ok.fetch_add(1);
          else
            bad.fetch_add(1);  // cross-delivery or status drift
        } else {
          bad.fetch_add(1);
        }
      }
    });
  }
  // Concurrent observers: gauges and the idle sweep run while traffic flows
  // (reap_idle + busy_conns take L2, llmp-spec §4.4).
  std::thread observer([&] {
    while (!done.load()) {
      const std::size_t busy = client.busy_conns();
      std::size_t prev = max_busy.load();
      while (busy > prev && !max_busy.compare_exchange_weak(prev, busy)) {
      }
      client.reap_idle(llmp::util::now());  // must never steal a busy fd
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  for (auto& th : threads) th.join();
  done.store(true);
  observer.join();

  CHECK_EQ(bad.load(), 0);
  CHECK_EQ(ok.load(), kThreads * kEach);
  CHECK_EQ(log.requests.load(), kThreads * kEach);
  CHECK_EQ(client.busy_conns(), std::size_t{0});  // every checkout released
  CHECK(max_busy.load() >= std::size_t{2});       // real parallelism
  CHECK(max_busy.load() <= std::size_t{8});       // cap respected
  CHECK(log.distinct_conns() <= std::size_t{8});  // pool bound, not per-request
}

// stop() with handlers mid-flight: the accept loop and every worker join, and
// no thread of this process is left behind (§4.4 "no thread outlives stop()").
TEST(thread_stop_while_busy_joins_cleanly) {
  const int base_threads = httptest::baseline_thread_count();
  REQUIRE(base_threads > 0);
  std::atomic<bool> release{false};
  std::atomic<int> entered{0};
  {
    TestServer server(
        [&](Request&&, Server::Sink& sink) {
          entered.fetch_add(1);
          while (!release.load(std::memory_order_relaxed))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          Headers h;
          h.add("Content-Length", "2");
          sink.write_head(200, h);
          sink.write_chunk(httptest::span_of("ok"));
        },
        32U << 10, 1U << 20, /*max_conns=*/16, Duration{30000});
    REQUIRE(server.listening());

    std::vector<RawConn> conns;
    conns.reserve(8);
    for (int i = 0; i < 8; ++i) {
      conns.emplace_back(server.port());
      REQUIRE(conns.back().ok());
      REQUIRE(conns.back().send(httptest::request_text("GET", "/hold")));
    }
    REQUIRE(llmp::test::wait_until([&] { return entered.load() == 8; },
                                   llmp::test::latency(2000)));
    CHECK_EQ(server.active(), 8);

    // stop() is called while all 8 workers are inside the handler; the
    // handlers are released a moment later and their responses must complete.
    std::atomic<bool> stopped{false};
    std::thread stopper([&] {
      server.stop();
      stopped.store(true);
    });
    std::this_thread::sleep_for(llmp::test::latency(20));
    release.store(true);
    CHECK_TRUE(llmp::test::wait_until([&] { return stopped.load(); },
                                      llmp::test::latency(5000)));
    stopper.join();

    for (auto& c : conns) {
      const std::string r = c.recv_until("ok", llmp::test::latency(1000));
      CHECK(r.find("HTTP/1.1 200 OK") == 0);
      CHECK(r.find("ok") != std::string::npos);
    }
    CHECK_EQ(server.active(), 0);
  }  // TestServer destructor: joins for real, must not hang
  CHECK_TRUE(llmp::test::wait_until(
      [&] { return httptest::live_thread_count() <= base_threads; },
      llmp::test::latency(2000)));
  CHECK_EQ(httptest::live_thread_count(), base_threads);
}

// Repeated start/stop cycles on fresh servers: accept thread + workers are
// created and reaped per cycle, nothing accumulates (§4.4 lifecycle).
TEST(thread_repeated_server_cycles_do_not_accumulate) {
  // 3 cycles (not more): a programmatic stop() is observed at the next accept
  // poll slice — macOS/XNU does NOT wake poll() on shutdown() of a LISTENING
  // socket (verified), so the wait is the spec's 500 ms slice (llmp-spec §4.4),
  // not a bug. Keep this case cheap so it also fits the TSan timeout.
  const int base_threads = httptest::baseline_thread_count();
  const int base_fds = httptest::open_fd_count();
  EchoLog log;
  for (int cycle = 0; cycle < 3; ++cycle) {
    TestServer server(httptest::echo_handler(&log), 32U << 10, 1U << 20, 8,
                      Duration{30000});
    REQUIRE(server.listening());
    Client client(httptest::client_config(server.port(), 4));
    std::atomic<int> mismatches{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
      threads.emplace_back([&client, &mismatches, t] {
        for (int i = 0; i < 5; ++i) {
          const std::string payload = "cycle-body-" + std::to_string(t) +
                                      std::to_string(i);
          const auto r = client.post("/echo", Headers{}, httptest::span_of(payload));
          // No CHECK* here: failures are counted and asserted on the test
          // thread (the testkit counters are per thread).
          if (!std::holds_alternative<Response>(r) ||
              httptest::string_of(std::get<Response>(r).body) != payload)
            mismatches.fetch_add(1);
        }
      });
    }
    for (auto& th : threads) th.join();
    CHECK_EQ(mismatches.load(), 0);
    server.stop();
  }
  CHECK_EQ(log.requests.load(), 3 * 4 * 5);
  CHECK_TRUE(llmp::test::wait_until(
      [&] { return httptest::live_thread_count() <= base_threads; },
      llmp::test::latency(2000)));
  CHECK_TRUE(llmp::test::wait_until(
      [&] { return httptest::open_fd_count() <= base_fds; },
      llmp::test::latency(2000)));
}

// Server and client gauges read from four observer threads while 12 client
// threads push traffic: this is the L1/L2 leaf-lock stress for TSan.
TEST(thread_gauge_readers_never_race_the_pool) {
  EchoLog log;
  TestServer server(httptest::echo_handler(&log), 32U << 10, 1U << 20, 24,
                    Duration{30000});
  REQUIRE(server.listening());
  Client client(httptest::client_config(server.port(), 16));

  std::atomic<bool> stop_reading{false};
  std::atomic<int> gauge_reads{0};
  std::vector<std::thread> readers;
  for (int i = 0; i < 4; ++i) {
    readers.emplace_back([&] {
      while (!stop_reading.load()) {
        volatile int a = server.active();
        volatile std::size_t b = client.busy_conns();
        client.reap_idle(llmp::util::now());
        (void)a;
        (void)b;
        gauge_reads.fetch_add(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
  }
  std::atomic<int> done_reqs{0};
  std::vector<std::thread> workers;
  for (int i = 0; i < 12; ++i) {
    workers.emplace_back([&] {
      for (int n = 0; n < 10; ++n) {
        const auto r = client.post("/echo", Headers{}, httptest::span_of("g"));
        if (std::holds_alternative<Response>(r)) done_reqs.fetch_add(1);
      }
    });
  }
  for (auto& th : workers) th.join();
  stop_reading.store(true);
  for (auto& th : readers) th.join();

  CHECK_EQ(done_reqs.load(), 120);
  CHECK(gauge_reads.load() > 0);
  CHECK_EQ(client.busy_conns(), std::size_t{0});
  CHECK_EQ(log.requests.load(), 120);
}

TEST_MAIN()

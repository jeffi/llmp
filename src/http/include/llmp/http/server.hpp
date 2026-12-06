#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>

#include <llmp/http/message.hpp>
#include <llmp/util/time.hpp>

#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace llmp::http {

using util::Duration;  // spec writes Duration unqualified (llmp-spec §5)

class Server {
 public:
  // Sink streams a response incrementally on the worker thread.
  // Framing rule (llmp-spec §8 invariant): if the handler's head carries
  // Content-Length, write_chunk writes raw body bytes with NO chunked framing
  // (and finish() validates bytes-sent == CL). If it does not, Sink applies
  // Transfer-Encoding: chunked itself. HTTP/1.0 request peers always get
  // CL-or-close (no chunked). For HEAD requests, write_chunk body bytes are
  // discarded (head only, per RFC).
  class Sink {
   public:
    void write_head(int status, const Headers&);
    void write_chunk(std::span<const std::byte>);  // flushes; false → client gone
    void finish();                                  // end chunked stream / close
    bool client_gone() const;                       // sticky after first write failure
    bool probe_hangup() const;                      // non-blocking poll() of the
                                                    // client fd (POLLHUP|POLLERR);
                                                    // safe from the worker between
                                                    // writes — feeds queued-wait
                                                    // CancelFn (llmp-spec §7.2)
    // Abort predicate for the WRITE path (v0.3, for the status stream): a
    // long-lived response must observe server stop and a stalled peer within one
    // poll slice instead of sitting out the pinned 30 s write budget — without
    // it, a wedged dashboard tab delays shutdown to the drain window's forced
    // socket shutdown. Unset (the default) preserves every existing handler's
    // behaviour byte-for-byte.
    void set_write_abort(std::function<bool()> abort);

   private:
    friend class Server;
    // NOTE(M2): PRIVATE state only; the frozen public surface above is
    // unchanged. A Sink streams exactly one response onto one peer fd, so it
    // needs the fd, the §2 framing decision, and the sticky failure flags.
    Sink(int fd, bool http10, bool head_request, bool keep_alive)
        : fd_(fd), http10_(http10), head_request_(head_request),
          keep_alive_(keep_alive) {}
    bool head_sent() const { return head_written_; }
    bool reusable() const { return !gone_ && !broken_ && keep_alive_; }

    int fd_ = -1;
    bool http10_ = false;
    bool head_request_ = false;
    bool keep_alive_ = false;
    bool chunked_ = false;      // Sink applies Transfer-Encoding: chunked
    bool body_allowed_ = true;  // false for HEAD / 1xx / 204 / 304
    bool head_written_ = false;
    bool finished_ = false;     // finish() ran (§2: it is idempotent)
    bool broken_ = false;       // Content-Length vs bytes-sent mismatch (§2)
    bool gone_ = false;         // sticky write failure (client_gone)
    std::uint64_t cl_want_ = 0;
    std::uint64_t sent_ = 0;
    std::function<bool()> write_abort_;  // set_write_abort; empty = the pinned
                                         // 30 s budget with no early exit
  };
  using Handler = std::function<void(Request&&, Sink&)>;

  bool listen(std::string_view host, uint16_t port, std::string& err);
  uint16_t port() const;                    // resolved (supports port 0 for tests)
  void serve(const Handler&);               // accept loop on calling thread
  void stop();                              // safe from any thread; wakes accept
  void set_limits(size_t max_header_bytes, size_t max_body_bytes, int max_conns,
                  Duration idle_timeout);   // per llmp-spec §8
  int active_conns() const;                 // worker threads serving requests
                                            // (pulled by StatusModel gauges)
  // NOTE(M2): the ONLY public-surface addition in this header, and it adds no
  // behaviour a caller invokes: the Server owns exactly one listening socket,
  // so it needs a deterministic owner (http.md §5 "every fd opened is closed on
  // every path"). serve() closes it when the accept loop exits; ~Server() is the
  // fallback for a Server that is torn down without serve(). Requires the accept
  // thread to be joined first — the §4.4 T1/T2 order the app and tests follow.
  ~Server();

 private:
  // NOTE(M2): PRIVATE implementation state only — every public signature above
  // is exactly the frozen stub. A thread-per-connection server needs the §4.4
  // L1 registry (conn count + joinable workers + listen fd state) and the §8
  // limits, which the M0 stub declared no storage for.
  struct ConnSlot {
    std::thread th;
    int fd = -1;        // peer fd, for the drain-window force-shutdown
    bool done = false;  // guarded by conns_mtx_; set after conn_loop returns
  };

  bool stopping() const;
  void reap_finished_locked();  // conns_mtx_ held: join exited workers
  void drain();                 // §4.4 T2 join order: ≤ 30 s window
  void close_listen_fd();       // read-and-clear under L1, close() outside it
  void admit(int fd, std::shared_ptr<const Handler> handler);
  void conn_loop(int fd, const std::string& peer, const Handler& handler) noexcept;

  mutable std::mutex conns_mtx_;  // L1 (llmp-spec §4.4): LEAF
  std::condition_variable conns_cv_;
  std::vector<std::unique_ptr<ConnSlot>> conns_;
  int active_ = 0;
  int listen_fd_ = -1;
  uint16_t port_ = 0;
  bool stopping_ = false;
  size_t max_header_bytes_ = 32U << 10;   // §8: 32 KiB → 431
  size_t max_body_bytes_ = 64ULL << 20;   // §8: --max-body-bytes → 413
  int max_conns_ = 512;                   // §8: --max-clients → over-cap 503
  Duration idle_timeout_{3600000};        // §8: --client-idle-timeout (1 h)
};

}  // namespace llmp::http

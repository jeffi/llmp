#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <variant>

#include <llmp/http/message.hpp>
#include <llmp/util/time.hpp>

#include <mutex>
#include <vector>

namespace llmp::http {

using util::Duration;   // spec writes these unqualified (llmp-spec §5)
using util::TimePoint;

class Client {                  // one instance per backend (owns its pool)
 public:
  // NOTE(m0): Error hoisted above its first use (spec listed it last;
  // C++ requires declaration before the return types below).
  enum class Error { ConnectRefused, ConnectTimeout, ConnectDns, TlsUnsupported,
                     SendFailed, RecvEof, RecvTimeout, BadResponse, TooManyConns };
  struct Config { std::string host; uint16_t port;
                  size_t max_conns; Duration connect_timeout,
                  nonstream_read_timeout, /* REQUEST path only (§8) */
                  probe_timeout,        // ← --probe-timeout, for probe()
                  idle_reap; };
  explicit Client(Config);
  ~Client();   // closes pooled fds deterministically (M2)
  struct Head { int status; Headers headers; };
  // Non-streaming POST: full response buffered.
  std::variant<Response, Error> post(std::string_view path, const Headers&,
                                     std::span<const std::byte> body);
  // Control-plane GET (llamacpp health/models/slots/erase, llamacpp §2):
  // DEDICATED connection — bypasses the pool (no L2) — bounds the ENTIRE
  // transaction (connect + head + body) by Config::probe_timeout. GET-only
  // surface; `action=erase` POSTs ride probe_post — same dedicated-connection
  // + probe_timeout rules.
  std::variant<Response, Error> probe(std::string_view path, const Headers&);
  std::variant<Response, Error> probe_post(std::string_view path,
                                           const Headers&);
  // M7 (decision #39): the measured tier's idle rate probe POSTs a small
  // JSON /completion body on the SAME dedicated-connection + probe_timeout
  // doctrine — a wedged backend costs one --probe-timeout tick, never the
  // 600 s request-path read timeout, and never touches the pool.
  std::variant<Response, Error> probe_post(std::string_view path,
                                           const Headers&,
                                           std::span<const std::byte> body);
  // Streaming POST (amendment #22): the head is delivered via `on_head` AT
  // RECEIPT — before any chunk_cb call — so the caller can write_head before
  // streaming bytes. Then chunk_cb per socket read (raw bytes, unframed
  // chunk-decoded). cancel_flag checked between reads. The return value is
  // the TERMINAL state: Stream{head} on clean end; Error on mid-stream
  // failure — if `on_head` already fired, the caller has the head (relay
  // already started; recovery is by closing the stream, not by return).
  // Rationale: the original frozen signature returned the head only with
  // the call's completion value, contradicting this comment's binding
  // contract ("head delivered when received") and making live relay
  // (proxy.md §2 step 8, §3 <25 ms inter-event) unimplementable.
  using HeadCb = std::function<void(const Head&)>;
  struct Stream { Head head; };
  std::variant<Stream, Error> post_stream(std::string_view path, const Headers&,
      std::span<const std::byte> body, HeadCb on_head,
      std::function<bool(std::span<const std::byte>)> chunk_cb,
      const std::atomic<bool>& cancel_flag);
  void reap_idle(TimePoint now);
  size_t busy_conns() const;

 private:
  // NOTE(M2): PRIVATE state and helpers only — every public signature above is
  // exactly the frozen stub. `pool_mtx_` is llmp-spec §4.4 L2 (per backend,
  // LEAF): it guards the free/busy bookkeeping ONLY, never an fd operation and
  // never a blocking call; a checked-out fd belongs to exactly one thread.
  // The §8 60 s DNS address cache lives under the same lock so the §4.4 lock
  // inventory stays exhaustive (no new lock was added; resolution itself
  // happens outside the lock).
  struct IdleConn {
    int fd;
    TimePoint since;  // when it was returned to the pool (reap_idle input)
  };

  // Pool checkout/release. acquire() returns false with *err set when no
  // connection can be had; on success *fd_out is a reusable fd, or -1 with
  // *needs_connect when the caller must dial (outside L2).
  bool acquire(int* fd_out, bool* needs_connect, Error* err);
  void release(int fd, bool reusable);  // fd < 0 → drop the busy reservation
  bool cached_addr(void* storage, std::size_t* len);      // sockaddr_storage bytes
  void remember_addr(const void* storage, std::size_t len, TimePoint at);
  bool dial(int* fd_out, Duration connect_budget, Error* err);
  // One request/response transaction. pooled=false is the dedicated
  // (unpooled) probe path: no L2, no pooling, probe_timeout end-to-end (§8).
  std::variant<Response, Error> request(Method method, std::string_view path,
                                        const Headers& headers,
                                        std::span<const std::byte> body,
                                        Duration read_timeout, bool pooled);

  Config cfg_;  // M0 storage
  mutable std::mutex pool_mtx_;
  std::vector<IdleConn> idle_;
  size_t busy_ = 0;
  std::string dns_bytes_;  // serialized sockaddr; std::string keeps POSIX
                           // types out of the public header
  TimePoint dns_at_{};
  bool dns_valid_ = false;
};

}  // namespace llmp::http

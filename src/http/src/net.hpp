#pragma once
// llmp::http module-PRIVATE socket helpers. Not a public header: the shared-
// seam manifest (00-infra §1.1) covers `<llmp/http/framing.hpp>` only, and
// http.md §5 pins "keep platform ifdefs confined to one .cpp" — every socket
// call and every platform ifdef of this module lives in net.cpp.
//
// Waiting discipline (llmp-spec §8): every call here is bounded. `overall`
// is the operation deadline (util::indefinite() = no deadline, used only for
// streaming reads whose liveness comes from upstream `--sse-ping-interval`);
// `slice` is the granularity at which `abort` is re-checked, so server stop /
// cancel_flag / util::stop_requested() are observed even with no deadline.
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>

#include <sys/socket.h>

#include <llmp/util/time.hpp>

namespace llmp::http::net {

using util::Duration;

// Abort predicate, evaluated between poll slices (llmp-spec §8: "stop is
// observed via poll() timeouts"; §7.2 CancelFn feeds the same shape).
using AbortFn = std::function<bool()>;

inline constexpr Duration kPollSlice{100};     // stream/read wake slice (§3)
inline constexpr Duration kAcceptSlice{500};   // accept-loop wake slice (§3)
inline constexpr Duration kWriteTimeout{30000};  // response/request write cap

// RAII fd owner — "every fd opened is closed on every path" (http.md §5).
class FdGuard {
 public:
  FdGuard() = default;
  explicit FdGuard(int fd) : fd_(fd) {}
  ~FdGuard();
  FdGuard(const FdGuard&) = delete;
  FdGuard& operator=(const FdGuard&) = delete;
  FdGuard(FdGuard&& o) noexcept;
  FdGuard& operator=(FdGuard&& o) noexcept;
  int get() const { return fd_; }
  explicit operator bool() const { return fd_ >= 0; }
  int release() {
    const int fd = fd_;
    fd_ = -1;
    return fd;
  }
  void reset(int fd = -1);

 private:
  int fd_ = -1;
};

// SIGPIPE masking, two layers (http.md §3 "Write path: partial writes loop;
// SIGPIPE masked"). WHO INSTALLS THE PROCESS-WIDE MASK: the SERVER does —
// Server::listen() calls this before binding, because per llmp-spec §4.2/§8
// every llmp process that writes sockets is a proxy hosting a listen socket,
// and the mask must exist before the first worker thread can write. Client
// and test code additionally get the per-socket mask below, so a client used
// without a Server in-process is still SIGPIPE-safe on macOS (SO_NOSIGPIPE)
// and Linux (MSG_NOSIGNAL on every send).
void ignore_sigpipe_process_wide();

// Per-socket mask: SO_NOSIGPIPE on macOS/BSD; on Linux send() carries
// MSG_NOSIGNAL instead (no setsockopt exists there).
void mask_sigpipe(int fd);

void set_nonblocking(int fd, bool on);
void set_tcp_nodelay(int fd);

enum class Wait { Ready, Timeout, Aborted, Error };

// poll() for `fd` readable (POLLIN). `wake_fd` (default -1) is an extra
// readable fd polled alongside (the util signal self-pipe); when IT is the
// ready one, `*wake_ready` is set and the result is Aborted.
Wait wait_readable(int fd, Duration overall, Duration slice, const AbortFn& abort,
                   int* err_out = nullptr, int wake_fd = -1,
                   bool* wake_ready = nullptr);

// Same, for POLLOUT (connect completion, write readiness).
Wait wait_writable(int fd, Duration overall, Duration slice,
                   const AbortFn& abort, int* err_out = nullptr);

// Non-blocking hangup probe (Sink::probe_hangup, llmp-spec §7.2 CancelFn):
// POLLHUP|POLLERR, or a POLLIN that reads as EOF via MSG_PEEK. Never blocks,
// never consumes data.
bool peer_hung_up(int fd);

enum class Io { Ok, Timeout, Aborted, PeerClosed, Error };

// Read ≥1 and ≤ dst.size() bytes. `*got` receives the byte count on Ok.
Io read_some(int fd, std::byte* dst, std::size_t n, Duration overall,
             Duration slice, const AbortFn& abort, std::size_t* got,
             int* err_out = nullptr);

// Write the whole buffer; loops partial writes (http.md §3).
bool write_all(int fd, const char* data, std::size_t len, Duration overall,
               Duration slice, const AbortFn& abort, int* err_out = nullptr);
bool write_all(int fd, std::span<const std::byte> bytes, Duration overall,
               Duration slice, const AbortFn& abort, int* err_out = nullptr);

enum class Connect { Ok, Refused, Timeout, Error };

// Non-blocking connect with timeout (DNS already resolved: §8 puts resolution
// in getaddrinfo at connect time, never on the main thread).
Connect connect_tcp(const sockaddr& addr, socklen_t len, Duration timeout,
                    int* fd_out, int* err_out = nullptr);

// Bind + listen on the first address getaddrinfo(AI_PASSIVE) yields that
// works; SO_REUSEADDR, non-blocking, CLOEXEC. port 0 → ephemeral, reported
// through *bound_port. Returns an fd or -1 (with `err` filled).
int listen_any(const std::string& host, uint16_t port, std::string& err,
               uint16_t* bound_port);

int accept_one(int listen_fd);  // non-blocking; -1 would block/error

// "ip:port" of the peer (§8: IPv6 rendered in brackets; IPv4-mapped IPv6 is
// rendered as plain IPv4).
std::string peer_string(int fd);

// Resolve host:port with getaddrinfo; multi-A → first IPv4, else first AAAA
// (llmp-spec §8). `err` gets the gai_strerror message on failure.
bool resolve_preferring_ipv4(const std::string& host, uint16_t port,
                             sockaddr_storage* out, socklen_t* len,
                             std::string& err);

}  // namespace llmp::http::net

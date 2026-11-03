#include "net.hpp"

#include <signal.h>  // sigaction (<csignal> does not declare it)

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <string>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

// Platform delta (llmp-spec decision #19c: macOS-primary, Linux-correct where
// cheap — http.md §5 "Linux needs MSG_NOSIGNAL, macOS SO_NOSIGPIPE"):
//   * macOS/BSD have no MSG_NOSIGNAL; they have SO_NOSIGPIPE per socket.
//   * Linux has both; MSG_NOSIGNAL is used on send() and SO_NOSIGPIPE is
//     simply unavailable, so mask_sigpipe() is a no-op there.
// Both layers are applied plus a process-wide SIG_IGN owned by Server::listen.
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) ||  \
    defined(__OpenBSD__) || defined(__DragonFly__)
#define LLMP_SO_NOSIGPIPE 1
#else
#define LLMP_SO_NOSIGPIPE 0
#endif

#if defined(MSG_NOSIGNAL)
#define LLMP_SEND_FLAGS MSG_NOSIGNAL
#else
#define LLMP_SEND_FLAGS 0
#endif

namespace llmp::http::net {
namespace {

constexpr int kNoTimeoutMs = -1;

// Duration → poll timeout in ms, saturating (poll takes a signed int).
int to_ms(Duration d) {
  if (util::is_indefinite(d)) return kNoTimeoutMs;
  const long long ms = d.count();
  if (ms < 0) return 0;
  if (ms > 2000000000LL) return 2000000000;  // ~23 days: poll's int ceiling
  return static_cast<int>(ms);
}

// poll() one fd (+ optional wake fd), retrying EINTR. Returns the ready mask
// for `fd`, or -1 on timeout, or -2 on a hard error (errno preserved).
long poll_once(int fd, short events, int ms, int wake_fd, bool* wake_ready) {
  pollfd pfds[2];
  nfds_t n = 0;
  pfds[n].fd = fd;
  pfds[n].events = events;
  pfds[n].revents = 0;
  ++n;
  if (wake_fd >= 0) {
    pfds[n].fd = wake_fd;
    pfds[n].events = POLLIN;
    pfds[n].revents = 0;
    ++n;
  }
  for (;;) {
    const int r = ::poll(pfds, n, ms);
    if (r > 0) {
      if (wake_ready != nullptr && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) == 0 &&
          n > 1 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        *wake_ready = true;
        return -1;  // the wake source fired: caller treats it as "aborted"
      }
      return pfds[0].revents;
    }
    if (r == 0) return -1;
    if (errno == EINTR) continue;  // signal handler (llmp-spec §4.4 self-pipe)
    return -2;
  }
}

// Shared poll loop: bounded by `overall`, `abort` re-checked every `slice`.
Wait wait_io_impl(int fd, short events, Duration overall, Duration slice,
                  const AbortFn& abort, int* err_out, int wake_fd,
                  bool* wake_ready) {
  const auto start = util::now();
  for (;;) {
    if (abort && abort()) return Wait::Aborted;
    int ms = to_ms(slice);
    if (!util::is_indefinite(overall)) {
      const auto elapsed = std::chrono::duration_cast<Duration>(util::now() - start);
      const long long left = overall.count() - elapsed.count();
      if (left <= 0) return Wait::Timeout;
      if (ms < 0 || static_cast<long long>(ms) > left) ms = static_cast<int>(left);
    }
    if (wake_ready) *wake_ready = false;
    const long ev = poll_once(fd, events, ms, wake_fd, wake_ready);
    if (ev == -2) {
      if (err_out) *err_out = errno;
      return Wait::Error;
    }
    if (ev == -1) {
      if (wake_ready && *wake_ready) return Wait::Aborted;
      if (!util::is_indefinite(overall)) {
        const auto elapsed =
            std::chrono::duration_cast<Duration>(util::now() - start);
        if (elapsed >= overall) return Wait::Timeout;
      }
      continue;  // slice expired: re-check abort(), keep waiting
    }
    return Wait::Ready;  // POLLIN / POLLHUP / POLLERR: recv() reports the rest
  }
}

}  // namespace

FdGuard::~FdGuard() {
  if (fd_ >= 0) ::close(fd_);
}

FdGuard::FdGuard(FdGuard&& o) noexcept : fd_(o.fd_) { o.fd_ = -1; }

FdGuard& FdGuard::operator=(FdGuard&& o) noexcept {
  if (this != &o) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = o.fd_;
    o.fd_ = -1;
  }
  return *this;
}

void FdGuard::reset(int fd) {
  if (fd_ >= 0) ::close(fd_);
  fd_ = fd;
}

void ignore_sigpipe_process_wide() {
  // Idempotent and polite: sigaction() with a null act QUERIES without
  // changing anything (POSIX, macOS + Linux), so a parent that deliberately
  // handles SIGPIPE keeps its handler; only the default disposition flips to
  // SIG_IGN. std::signal() could not do this — it overwrites before telling
  // you what was there.
  struct sigaction old{};
  if (::sigaction(SIGPIPE, nullptr, &old) != 0) return;
  if (old.sa_handler != SIG_DFL) return;  // already ignored, or parent-owned
  struct sigaction sa{};
  sa.sa_handler = SIG_IGN;
  sigemptyset(&sa.sa_mask);  // macro on macOS: must NOT be ::-qualified
  ::sigaction(SIGPIPE, &sa, nullptr);
}

void mask_sigpipe(int fd) {
#if LLMP_SO_NOSIGPIPE
  const int on = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#else
  (void)fd;  // Linux: MSG_NOSIGNAL on send() covers it (see header comment)
#endif
}

void set_nonblocking(int fd, bool on) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) return;
  const int want = on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
  if (want != flags) ::fcntl(fd, F_SETFL, want);
  ::fcntl(fd, F_SETFD, FD_CLOEXEC);
}

void set_tcp_nodelay(int fd) {
  const int on = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
}

Wait wait_readable(int fd, Duration overall, Duration slice, const AbortFn& abort,
                   int* err_out, int wake_fd, bool* wake_ready) {
  return wait_io_impl(fd, POLLIN, overall, slice, abort, err_out, wake_fd, wake_ready);
}

Wait wait_writable(int fd, Duration overall, Duration slice, const AbortFn& abort,
                   int* err_out) {
  return wait_io_impl(fd, POLLOUT, overall, slice, abort, err_out, -1, nullptr);
}

bool peer_hung_up(int fd) {
  pollfd pfd{};
  pfd.fd = fd;
  pfd.events = POLLIN;  // level info only: revents carries POLLHUP|POLLERR
  for (;;) {
    const int r = ::poll(&pfd, 1, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;  // timeout/error: a hangup probe never blocks
    if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) return true;
    if ((pfd.revents & POLLIN) != 0) {
      char probe = 0;
      const ssize_t n = ::recv(fd, &probe, 1, MSG_PEEK);
      if (n == 0) return true;  // EOF pending: client is gone
      if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return true;
    }
    return false;
  }
}

Io read_some(int fd, std::byte* dst, std::size_t n, Duration overall,
             Duration slice, const AbortFn& abort, std::size_t* got,
             int* err_out) {
  for (;;) {
    const Wait w = wait_readable(fd, overall, slice, abort, err_out);
    if (w == Wait::Timeout) return Io::Timeout;
    if (w == Wait::Aborted) return Io::Aborted;
    if (w == Wait::Error) return Io::Error;
    const ssize_t r = ::recv(fd, dst, n, 0);
    if (r > 0) {
      if (got) *got = static_cast<std::size_t>(r);
      return Io::Ok;
    }
    if (r == 0) return Io::PeerClosed;
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
    if (err_out) *err_out = errno;
    return Io::Error;
  }
}

bool write_all(int fd, const char* data, std::size_t len, Duration overall,
               Duration slice, const AbortFn& abort, int* err_out) {
  const auto start = util::now();
  std::size_t done = 0;
  while (done < len) {
    if (abort && abort()) return false;
    int ms = to_ms(slice);
    if (!util::is_indefinite(overall)) {
      const auto elapsed = std::chrono::duration_cast<Duration>(util::now() - start);
      const long long left = overall.count() - elapsed.count();
      if (left <= 0) {
        if (err_out) *err_out = ETIMEDOUT;
        return false;
      }
      if (ms < 0 || static_cast<long long>(ms) > left) ms = static_cast<int>(left);
    }
    const long ev = poll_once(fd, POLLOUT, ms, -1, nullptr);
    if (ev == -2) {
      if (err_out) *err_out = errno;
      return false;
    }
    if (ev == -1) {
      if (!util::is_indefinite(overall)) {
        const auto elapsed = std::chrono::duration_cast<Duration>(util::now() - start);
        if (elapsed >= overall) {
          if (err_out) *err_out = ETIMEDOUT;
          return false;
        }
      }
      continue;
    }
    const ssize_t r = ::send(fd, data + done, len - done, LLMP_SEND_FLAGS);
    if (r > 0) {
      done += static_cast<std::size_t>(r);
      continue;
    }
    if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
      continue;
    if (err_out) *err_out = errno;
    return false;  // EPIPE / ECONNRESET → caller marks the peer gone
  }
  return true;
}

bool write_all(int fd, std::span<const std::byte> bytes, Duration overall,
               Duration slice, const AbortFn& abort, int* err_out) {
  return write_all(fd, reinterpret_cast<const char*>(bytes.data()), bytes.size(),
                   overall, slice, abort, err_out);
}

Connect connect_tcp(const sockaddr& addr, socklen_t len, Duration timeout,
                    int* fd_out, int* err_out) {
  const int fd = ::socket(addr.sa_family, SOCK_STREAM, 0);
  if (fd < 0) {
    if (err_out) *err_out = errno;
    return Connect::Error;
  }
  mask_sigpipe(fd);
  set_nonblocking(fd, true);
  set_tcp_nodelay(fd);
  int err = 0;
  socklen_t elen = sizeof err;
  if (::connect(fd, &addr, len) == 0) {
    *fd_out = fd;
    return Connect::Ok;
  }
  if (errno != EINPROGRESS && errno != EINTR) {
    const int e = errno;
    ::close(fd);
    if (err_out) *err_out = e;
    return e == ECONNREFUSED ? Connect::Refused : Connect::Error;
  }
  const Wait w = wait_writable(fd, timeout, timeout, nullptr);
  if (w == Wait::Timeout) {
    ::close(fd);
    if (err_out) *err_out = ETIMEDOUT;
    return Connect::Timeout;
  }
  if (w != Wait::Ready) {
    const int e = errno;
    ::close(fd);
    if (err_out) *err_out = e;
    return Connect::Error;
  }
  if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
    ::close(fd);
    if (err_out) *err_out = err != 0 ? err : ECONNREFUSED;
    return err == ECONNREFUSED ? Connect::Refused : Connect::Error;
  }
  *fd_out = fd;
  return Connect::Ok;
}

int listen_any(const std::string& host, uint16_t port, std::string& err,
               uint16_t* bound_port) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;
  const std::string svc = std::to_string(port);
  addrinfo* res = nullptr;
  const int gai =
      ::getaddrinfo(host.empty() ? nullptr : host.c_str(), svc.c_str(), &hints, &res);
  if (gai != 0 || res == nullptr) {
    err = "resolve listen host: ";
    err += gai_strerror(gai);
    return -1;
  }
  int fd = -1;
  int last_errno = 0;
  for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
    const int candidate = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (candidate < 0) {
      last_errno = errno;
      continue;
    }
    const int on = 1;
    ::setsockopt(candidate, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    // An AF_INET6 listener binds dual-stack (llmp-spec §8: "`::` binds
    // dual-stack"); IPv4 clients then arrive as IPv4-mapped peers, which
    // peer_string() renders as plain IPv4.
    if (ai->ai_family == AF_INET6) {
      const int v6only = 0;
      ::setsockopt(candidate, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof v6only);
    }
    if (::bind(candidate, ai->ai_addr, ai->ai_addrlen) == 0 &&
        ::listen(candidate, 128) == 0) {
      fd = candidate;
      break;
    }
    last_errno = errno;
    ::close(candidate);
  }
  ::freeaddrinfo(res);
  if (fd < 0) {
    err = "bind/listen: ";
    err += std::strerror(last_errno);
    return -1;
  }
  set_nonblocking(fd, true);
  set_tcp_nodelay(fd);
  if (bound_port != nullptr) {
    sockaddr_storage ss{};
    socklen_t slen = sizeof ss;
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &slen) == 0) {
      if (ss.ss_family == AF_INET) {
        *bound_port = ntohs(reinterpret_cast<sockaddr_in*>(&ss)->sin_port);
      } else if (ss.ss_family == AF_INET6) {
        *bound_port = ntohs(reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port);
      }
    }
  }
  return fd;
}

int accept_one(int listen_fd) {
  sockaddr_storage peer{};
  socklen_t plen = sizeof peer;
  const int fd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(&peer), &plen);
  if (fd < 0) return -1;
  set_nonblocking(fd, true);
  set_tcp_nodelay(fd);
  mask_sigpipe(fd);
  return fd;
}

std::string peer_string(int fd) {
  sockaddr_storage ss{};
  socklen_t len = sizeof ss;
  if (::getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &len) != 0) return "?";
  char host[NI_MAXHOST] = {0};
  if (ss.ss_family == AF_INET) {
    const auto* in = reinterpret_cast<sockaddr_in*>(&ss);
    if (::inet_ntop(AF_INET, &in->sin_addr, host, sizeof host) == nullptr) return "?";
    return std::string(host) + ":" + std::to_string(ntohs(in->sin_port));
  }
  if (ss.ss_family == AF_INET6) {
    const auto* in6 = reinterpret_cast<sockaddr_in6*>(&ss);
    if (IN6_IS_ADDR_V4MAPPED(&in6->sin6_addr)) {  // dual-stack listener (§8)
      char v4[INET_ADDRSTRLEN] = {0};
      if (::inet_ntop(AF_INET, &in6->sin6_addr.s6_addr[12], v4, sizeof v4) == nullptr)
        return "?";
      return std::string(v4) + ":" + std::to_string(ntohs(in6->sin6_port));
    }
    if (::inet_ntop(AF_INET6, &in6->sin6_addr, host, sizeof host) == nullptr)
      return "?";
    return std::string("[") + host + "]:" + std::to_string(ntohs(in6->sin6_port));
  }
  return "?";
}

bool resolve_preferring_ipv4(const std::string& host, uint16_t port,
                             sockaddr_storage* out, socklen_t* len,
                             std::string& err) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  const std::string svc = std::to_string(port);
  addrinfo* res = nullptr;
  const int gai = ::getaddrinfo(host.c_str(), svc.c_str(), &hints, &res);
  if (gai != 0 || res == nullptr) {
    err = gai_strerror(gai);
    return false;
  }
  addrinfo* pick = nullptr;
  for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next)
    if (ai->ai_family == AF_INET) {
      pick = ai;
      break;
    }
  if (pick == nullptr)
    for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next)
      if (ai->ai_family == AF_INET6) {
        pick = ai;
        break;
      }
  if (pick == nullptr || pick->ai_addrlen > sizeof(sockaddr_storage)) {
    err = "no usable address for host";
    ::freeaddrinfo(res);
    return false;
  }
  std::memcpy(out, pick->ai_addr, static_cast<std::size_t>(pick->ai_addrlen));
  *len = pick->ai_addrlen;
  ::freeaddrinfo(res);
  return true;
}

}  // namespace llmp::http::net

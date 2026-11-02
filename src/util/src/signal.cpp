#include <llmp/util/signal.hpp>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <mutex>

#include <fcntl.h>
#include <unistd.h>

namespace llmp::util {
namespace {

static_assert(std::atomic<bool>::is_always_lock_free,
              "signal handler requires a lock-free stop flag (§4.4 whitelist)");

int g_wake_read = -1;   // self-pipe: poll()-able wake fd (read end)
int g_wake_write = -1;  // written by the handler; kept process-wide
std::mutex g_install_mtx;

extern "C" void on_signal(int sig) {
  // Async-signal-safe only: lock-free store + one write() to the self-pipe
  // (llmp-spec §4.4 atomics whitelist).
  llmp::util::stop_requested().store(true, std::memory_order_release);
  if (g_wake_write >= 0) {
    const unsigned char byte = (sig == SIGINT) ? 'I' : 'T';
    const ssize_t n = ::write(g_wake_write, &byte, 1);
    (void)n;  // EAGAIN/EPIPE: pipe full — the flag is the source of truth
  }
}

}  // namespace

void install_signal_handlers() {
  std::lock_guard<std::mutex> g(g_install_mtx);
  stop_requested();  // force the function-local static to initialize before
                     // a handler can ever run (init guard is not signal-safe)
  if (g_wake_read < 0) {
    int fds[2];
    if (::pipe(fds) == 0) {
      ::fcntl(fds[0], F_SETFL, O_NONBLOCK);  // never block a poll()-er
      ::fcntl(fds[1], F_SETFL, O_NONBLOCK);  // never block the handler
      ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
      ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
      g_wake_read = fds[0];
      g_wake_write = fds[1];
    } else {
      std::fprintf(stderr, "llmp: signal wake pipe unavailable (errno %d)\n", errno);
    }
  }
  struct sigaction sa {};
  sa.sa_handler = &on_signal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART;  // blocking socket calls resume; poll()-based
                             // waiters wake on the pipe byte regardless
  ::sigaction(SIGINT, &sa, nullptr);
  ::sigaction(SIGTERM, &sa, nullptr);
}

std::atomic<bool>& stop_requested() {
  static std::atomic<bool> flag{false};
  return flag;
}

int wakeup_fd() { return g_wake_read; }  // -1 before install

}  // namespace llmp::util

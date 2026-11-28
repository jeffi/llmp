#pragma once
// llmp testkit — home-grown, dependency-free, header-only (00-infra §3).
// Auto-registration via static initializers; TEST_MAIN() provides main().
// Exit code = number of failed cases; argv[1] optionally filters by substring.
#include <unistd.h>  // mkdtemp, close
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <pthread.h>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace llmp::test {

struct RequireFailed {};

using TestFn = void (*)();
struct Case {
  const char* name;
  TestFn fn;
};

inline std::vector<Case>& cases() {
  static std::vector<Case> c;
  return c;
}
inline bool register_case(const char* name, TestFn fn) {
  cases().push_back({name, fn});
  return true;
}
inline int& case_failures() {
  static thread_local int n = 0;
  return n;
}

template <class T>
inline std::string show(const T& v) {
  if constexpr (requires(std::ostream& os, const T x) { os << x; }) {
    std::ostringstream os;
    os << v;
    return os.str();
  } else {
    return "<unprintable>";
  }
}

inline void report(const char* file, int line, const std::string& what) {
  std::cout << "  FAIL " << file << ":" << line << ": " << what << "\n";
  ++case_failures();
}

// Timing slack (00-infra §4): every real-time latency assertion must go
// through latency(ms); CI hosts set the slack they measured for their
// hardware (scripts/ci.sh default 4, constrained runners higher).
// Raw ms assertions banned.
inline double slack() {
  static double s = [] {
    const char* e = std::getenv("LLMP_TEST_SLACK");
    double v = e ? std::atof(e) : 1.0;
    return v > 0 ? v : 1.0;
  }();
  return s;
}
inline std::chrono::milliseconds latency(int ms) {
  return std::chrono::milliseconds(
      static_cast<long long>(ms * slack()) + 1);
}

// ---- helpers ----
inline int LoopbackPort() {  // bind-0 then release
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = 0;
  socklen_t len = sizeof a;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 ||
      ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
    ::close(fd);
    return -1;
  }
  int port = ntohs(a.sin_port);
  ::close(fd);
  return port;
}

class TempDir {
 public:
  explicit TempDir(std::string_view prefix = "llmp") {
    auto base = (std::filesystem::temp_directory_path() /
                 (std::string(prefix) + "-XXXXXX"))
                    .string();
    std::vector<char> tmpl(base.begin(), base.end());
    tmpl.push_back('\0');
    if (const char* p = ::mkdtemp(tmpl.data())) path_ = p;
  }
  ~TempDir() {
    std::error_code ec;
    if (!path_.empty()) std::filesystem::remove_all(path_, ec);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

template <class Pred>
inline bool wait_until(Pred pred, std::chrono::milliseconds timeout,
                       std::chrono::milliseconds interval =
                           std::chrono::milliseconds(1)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(interval);
  }
  return pred();
}

// CI case exclusions (LLMP_TEST_CASE_EXCLUDE: comma-separated case-name
// substrings) let a named host skip specific cases whose bounds assume
// faster hardware than the host provides (e.g. wall-clock-paced estimator
// windows on 2-core runners). Skips print [ SKIP ], never silent, and a
// binary whose cases all end up unrunned errors out — no silent green.
inline bool case_excluded(const char* excl, const char* name) {
  for (const char* t = excl; t && *t;) {
    const char* comma = std::strchr(t, ',');
    const std::size_t n = comma ? static_cast<std::size_t>(comma - t)
                                : std::strlen(t);
    const std::string tok(t, n);
    if (!tok.empty() && std::strstr(name, tok.c_str()) != nullptr) return true;
    if (!comma) break;
    t = comma + 1;
  }
  return false;
}

// Hang watchdog (LLMP_HANGWATCH_SECONDS): four consecutive blind ctest
// kills of test_tune_load survived EVERY bounded-wait layer we added —
// unitbuf traces, sliced await timelines, bounded kit connect, bounded
// production net::connect_tcp — silent at 240 s while all evidence said
// no wait could still be open. When bounded waits cannot explain a
// hang, the only honest instrument is the wedged thread's own stack.
//
// Mechanics: SIGUSR1 is blocked on every thread EXCEPT the main test
// thread, so the kernel must deliver the watchdog's signal to the
// thread that is actually wedged; the handler captures and writes its
// backtrace (async-signal-safe path), then returns. A second fire is
// ignored; the watchdog then _exit(124)s — a FAILED run whose output
// ctest prints (stack included) beats a Timeout whose output is
// nothing. Opt-in: unset env = no handler, no thread, no behavior.
#if __has_include(<execinfo.h>)
extern "C" {
// Declared explicitly: macOS execinfo.h and glibc execinfo.h both hide
// these behind feature macros that -std=c++XX (STRICT_ANSI) clears. The
// ABI is stable libSystem/glibc — this matches it exactly.
int backtrace(void** array, int size);
void backtrace_symbols_fd(void* const* array, int size, int fd);
}

inline void hangwatch_handler(int) {
  void* frames[64];
  const int n = backtrace(frames, 64);
  const char hdr[] = "\nHANGWATCH: main-thread backtrace "
                     "(silence exceeded the bounded-wait model)\n";
  const ssize_t rc = ::write(2, hdr, sizeof hdr - 1);
  static_cast<void>(rc);
  // frames[0]=handler, frames[1]=sigtramp, frames[2]=interrupted site —
  // print FROM the interrupted site so the wedged frame leads the dump.
  backtrace_symbols_fd(frames + (n > 2 ? 2 : n), n > 2 ? n - 2 : 0, 2);
}
#endif

inline void start_hangwatch() {
#if __has_include(<execinfo.h>)
  const char* env = std::getenv("LLMP_HANGWATCH_SECONDS");
  if (env == nullptr || *env == '\0') return;
  const long secs = std::atol(env);
  if (secs <= 0) return;
  std::signal(SIGUSR1, hangwatch_handler);
  sigset_t usr1;
  sigemptyset(&usr1);
  sigaddset(&usr1, SIGUSR1);
  // Main: receiver. Others (incl. the watchdog below): blocked.
  sigset_t blocked;
  sigemptyset(&blocked);
  sigaddset(&blocked, SIGUSR1);
  std::thread([secs, blocked] {
    pthread_sigmask(SIG_BLOCK, &blocked, nullptr);
    std::this_thread::sleep_for(std::chrono::seconds(secs));
    ::kill(::getpid(), SIGUSR1);  // dumps the main thread's stack
    std::this_thread::sleep_for(std::chrono::seconds(15));
    const char bye[] = "\nHANGWATCH: exit(124) — dump above is the evidence\n";
    const ssize_t rc = ::write(2, bye, sizeof bye - 1);
    static_cast<void>(rc);
    _exit(124);  // loud FAIL before ctest's blind kill; output preserved
  }).detach();
#endif
}

inline int run_all(const char* filter) {
  // Unbuffered so case progress survives a kill. ctest captures stdout to a
  // pipe, libc full-buffers it, and a ctest --timeout kill happens BEFORE any
  // flush: --output-on-failure then dumps NOTHING and a hang is undebuggable
  // (observed: test_tune_load killed at the cap with zero output, twice).
  // unitbuf flushes every insertion, so the dump shows exactly the case that
  // was in flight — and its FAIL lines — the moment the harness dies.
  std::cout << std::unitbuf;
  start_hangwatch();
  const char* excl = std::getenv("LLMP_TEST_CASE_EXCLUDE");
  int ran = 0, failed = 0;
  for (const auto& c : cases()) {
    if (filter && !std::strstr(c.name, filter)) continue;
    if (excl && *excl && case_excluded(excl, c.name)) {
      std::cout << "[ SKIP ] " << c.name << "\n";
      continue;
    }
    ++ran;
    case_failures() = 0;
    std::cout << "[ RUN  ] " << c.name << "\n";
    try {
      c.fn();
    } catch (const RequireFailed&) {
      std::cout << "  REQUIRE failed — case aborted\n";
      ++case_failures();
    } catch (const std::exception& e) {
      std::cout << "  unexpected std::exception: " << e.what() << "\n";
      ++case_failures();
    } catch (...) {
      std::cout << "  unexpected exception\n";
      ++case_failures();
    }
    if (case_failures()) {
      ++failed;
      std::cout << "[ FAIL ] " << c.name << "\n";
    } else {
      std::cout << "[ PASS ] " << c.name << "\n";
    }
  }
  std::cout << ran - failed << "/" << ran << " passed"
            << (filter ? " (filtered)" : "") << "\n";
  if (!ran) {
    std::cout << "error: no tests matched\n";
    return 1;
  }
  return failed > 125 ? 125 : failed;
}

}  // namespace llmp::test

#define TEST(name)                                                    \
  static void name();                                                 \
  static const bool llmp_reg_##name =                                 \
      ::llmp::test::register_case(#name, &name);                      \
  static void name()

#define CHECK(expr)                                                   \
  do {                                                                \
    if (!(expr))                                                      \
      ::llmp::test::report(__FILE__, __LINE__, "CHECK(" #expr ")");   \
  } while (0)

#define CHECK_TRUE(expr) CHECK(expr)
#define CHECK_FALSE(expr) CHECK(!(expr))

#define CHECK_EQ(a, b)                                                        \
  do {                                                                        \
    const auto& llmp_a = (a);                                                 \
    const auto& llmp_b = (b);                                                 \
    if (!(llmp_a == llmp_b))                                                  \
      ::llmp::test::report(                                                   \
          __FILE__, __LINE__,                                                 \
          std::string("CHECK_EQ(" #a ", " #b ") -> ") +                       \
              ::llmp::test::show(llmp_a) + " vs " + ::llmp::test::show(llmp_b)); \
  } while (0)

#define CHECK_CONTAINS(haystack, needle)                                      \
  do {                                                                        \
    const std::string llmp_h = (haystack);                                    \
    const std::string llmp_n = (needle);                                      \
    if (llmp_h.find(llmp_n) == std::string::npos)                             \
      ::llmp::test::report(__FILE__, __LINE__,                                \
                           std::string("CHECK_CONTAINS: <") +                 \
                               ::llmp::test::show(llmp_h) +                   \
                               "> lacks <" + ::llmp::test::show(llmp_n) + ">"); \
  } while (0)

#define CHECK_EQ_MSG(a, b, msg)                                               \
  do {                                                                        \
    const auto& llmp_a = (a);                                                 \
    const auto& llmp_b = (b);                                                 \
    if (!(llmp_a == llmp_b))                                                  \
      ::llmp::test::report(__FILE__, __LINE__,                                \
                           std::string("CHECK_EQ(" #a ", " #b "): ") + (msg) +\
                               " -> " + ::llmp::test::show(llmp_a) + " vs " + \
                               ::llmp::test::show(llmp_b));                   \
  } while (0)

#define REQUIRE(expr)                                                     \
  do {                                                                    \
    if (!(expr)) {                                                        \
      ::llmp::test::report(__FILE__, __LINE__, "REQUIRE(" #expr ")");     \
      throw ::llmp::test::RequireFailed{};                                \
    }                                                                     \
  } while (0)

#define REQUIRE_MSG(expr, msg)                                            \
  do {                                                                    \
    if (!(expr)) {                                                        \
      ::llmp::test::report(__FILE__, __LINE__,                            \
                           std::string("REQUIRE(" #expr "): ") + (msg));  \
      throw ::llmp::test::RequireFailed{};                                \
    }                                                                     \
  } while (0)

#define TEST_MAIN()                                                       \
  int main(int argc, char** argv) {                                       \
    return ::llmp::test::run_all(argc > 1 ? argv[1] : nullptr);           \
  }

#pragma once
// Shared mockllama subprocess harness for tests/llamacpp — factored out of
// test_mockllama.cpp at M4 (llamacpp §4 drives adapters against mockllama).
// Binary discovery: LLMP_MOCKLLAMA env, else argv[0]-relative ./mockllama.
// Every test using this needs a CUSTOM main (not TEST_MAIN) to call
// resolve_binary(argv[0]) before any case spawns the binary.
//
// RAII law: MockProc's dtor SIGKILLs + reaps; any path that must abort a
// case (REQUIRE throw) while other resources wait on the mock must call
// kill_now() BEFORE unwinding (see test_mockllama.cpp ThreadCleanup).
#include <sys/wait.h>
#include <poll.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <llmp/http/client.hpp>
#include <llmp/json/json.hpp>
#include <llmp/util/time.hpp>

namespace mtest {

inline std::string g_binary;  // resolved in main() before any case runs

inline void resolve_binary(const char* argv0) {
  if (const char* env = std::getenv("LLMP_MOCKLLAMA"); env && *env) {
    g_binary = env;
    return;
  }
  // Tests and the mockllama binary build into the same build directory.
  std::error_code ec;
  auto dir = std::filesystem::path(argv0).parent_path();
  auto cand = dir / "mockllama";
  if (std::filesystem::exists(cand, ec)) {
    g_binary = cand.string();
    return;
  }
  cand = std::filesystem::current_path(ec) / "mockllama";
  if (std::filesystem::exists(cand, ec)) g_binary = cand.string();
}

// ---------------------------------------------------------------- byte helpers

inline std::string string_of(const llmp::http::Bytes& b) {
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());  // NOLINT
}

inline std::span<const std::byte> span_of(std::string_view s) {
  return {reinterpret_cast<const std::byte*>(s.data()), s.size()};  // NOLINT
}

// --------------------------------------------------------------- subprocess --

class MockProc {
 public:
  explicit MockProc(const std::vector<std::string>& args) {
    std::vector<std::string> all{g_binary};
    for (const auto& a : args) all.push_back(a);
    int pipefd[2];
    if (::pipe(pipefd) != 0) return;
    const pid_t pid = ::fork();
    if (pid < 0) {
      ::close(pipefd[0]);
      ::close(pipefd[1]);
      return;
    }
    if (pid == 0) {
      ::close(pipefd[0]);
      if (::dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(127);
      ::close(pipefd[1]);
      std::vector<char*> argv;
      for (auto& s : all) argv.push_back(const_cast<char*>(s.c_str()));
      argv.push_back(nullptr);
      ::execv(g_binary.c_str(), argv.data());
      _exit(127);
    }
    ::close(pipefd[1]);
    out_fd_ = pipefd[0];
    pid_ = pid;
    // Readiness: the first stdout line names the bound main port.
    ready_port_ = parse_port(read_line(std::chrono::seconds(10)), "");
    for (const auto& a : args) {
      if (a == "--control-port") {
        control_port_ = parse_port(read_line(std::chrono::seconds(10)), "control");
        break;
      }
    }
  }
  ~MockProc() {
    if (pid_ > 0 && alive()) {
      ::kill(pid_, SIGKILL);
      int st = 0;
      ::waitpid(pid_, &st, 0);
    }
    if (out_fd_ >= 0) ::close(out_fd_);
  }
  MockProc(const MockProc&) = delete;
  MockProc& operator=(const MockProc&) = delete;

  bool started() const { return pid_ > 0; }
  uint16_t port() const { return ready_port_; }
  uint16_t control_port() const { return control_port_; }

  // SIGKILL + reap now (§ integration tests may kill mid-stream). Used by the
  // abort-unwind cleanup so blocked client threads error out instead of
  // hanging the process.
  void kill_now() {
    if (pid_ > 0 && alive()) {
      ::kill(pid_, SIGKILL);
      int st = 0;
      ::waitpid(pid_, &st, 0);
    }
  }

  bool alive() const {
    if (pid_ <= 0) return false;
    int st = 0;
    const pid_t r = ::waitpid(pid_, &st, WNOHANG);
    if (r == pid_) {
      const_cast<MockProc*>(this)->exited_ = true;
      const_cast<MockProc*>(this)->status_ = st;
      return false;
    }
    return r == 0;
  }

  // SIGTERM → the clean-shutdown path; returns the exit code (-1 on timeout).
  int terminate(int timeout_ms = 10000) {
    if (pid_ <= 0) return -1;
    ::kill(pid_, SIGTERM);
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      if (!alive()) return exited_ ? WEXITSTATUS(status_) : -1;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return -1;
  }

  std::string drain_stdout() {  // whatever remains ("" after EOF)
    std::string out;
    for (;;) {
      pollfd p{out_fd_, POLLIN, 0};
      const int r = ::poll(&p, 1, 50);
      if (r <= 0) return out;
      char buf[512];
      const ssize_t n = ::read(out_fd_, buf, sizeof buf);
      if (n <= 0) return out;
      out.append(buf, static_cast<size_t>(n));
    }
  }

 private:
  std::string read_line(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::string line;
    while (std::chrono::steady_clock::now() < deadline) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      pollfd p{out_fd_, POLLIN, 0};
      const int pr = ::poll(&p, 1, static_cast<int>(left.count()));
      if (pr < 0) {
        if (errno == EINTR) continue;
        return line;
      }
      if (pr == 0) break;
      char c = 0;
      const ssize_t n = ::read(out_fd_, &c, 1);
      if (n <= 0) break;
      if (c == '\n') return line;
      line.push_back(c);
    }
    return line;
  }

  static uint16_t parse_port(const std::string& line, std::string_view tag) {
    if (line.find(tag) == std::string::npos) return 0;
    const size_t colon = line.rfind(':');
    if (colon == std::string::npos) return 0;
    std::string digits;
    for (size_t i = colon + 1; i < line.size() && isdigit((unsigned char)line[i]); ++i)
      digits.push_back(line[i]);
    return static_cast<uint16_t>(std::atoi(digits.c_str()));
  }

  int out_fd_ = -1;
  pid_t pid_ = -1;
  bool exited_ = false;
  int status_ = 0;
  uint16_t ready_port_ = 0;
  uint16_t control_port_ = 0;
};

// --------------------------------------------------------------------- client

inline llmp::http::Client make_client(uint16_t port,
                                      llmp::util::Duration probe_timeout =
                                          llmp::util::Duration{2000},
                                      size_t max_conns = 4) {
  llmp::http::Client::Config cfg;
  cfg.host = "127.0.0.1";
  cfg.port = port;
  cfg.max_conns = max_conns;
  cfg.connect_timeout = llmp::util::Duration{2000};
  cfg.nonstream_read_timeout = llmp::util::Duration{15000};
  cfg.probe_timeout = probe_timeout;
  cfg.idle_reap = llmp::util::Duration{30000};
  return llmp::http::Client(cfg);
}

inline const llmp::http::Response* ok_response(
    std::variant<llmp::http::Response, llmp::http::Client::Error>& r) {
  return std::get_if<llmp::http::Response>(&r);
}

inline std::string chat_body(std::string_view user_text, bool stream) {
  return std::string("{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\",\"content\":\"") +
         std::string(user_text) + "\"}],\"stream\":" + (stream ? "true" : "false") + "}";
}

// Control-plane GET returning parsed JSON (Value() = Null on any failure).
inline llmp::json::Value get_json(llmp::http::Client& c, std::string_view path,
                                  int* status = nullptr) {
  auto r = c.probe(path, llmp::http::Headers{});
  const llmp::http::Response* res = ok_response(r);
  if (status) *status = res ? res->status : -1;
  if (!res || res->status != 200) return llmp::json::Value();
  const auto parsed = llmp::json::parse(string_of(res->body));
  if (const auto* p = std::get_if<llmp::json::Value>(&parsed)) return *p;
  return llmp::json::Value();
}

}  // namespace mtest

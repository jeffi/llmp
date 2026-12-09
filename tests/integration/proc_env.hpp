#pragma once
// Shared harness for tests/integration — the llmp binary as a real subprocess
// (CLI-only config, exactly how users run it; app-integration §3).
//
//   * LmpProc spawns `llmp`, parses the EFFECTIVE bound port from the startup
//     banner ("listening on <host>:<port>", log Info → stderr), and RAII-kills
//     like mockllama_proc.hpp (kill-on-abort, never orphan). stderr/stdout go
//     to a TEMP FILE, not a pipe: a full pipe would apply back-pressure to
//     llmp's chatty stderr and could stall it mid-test (subprocess hygiene).
//   * RawConn is a tiny blocking HTTP/1.1 client (connect/send/poll-read,
//     chunked + CL decoding) so choreographed scenarios run on ONE thread:
//     in-flight requests are just open sockets, REQUIRE-aborts unwind through
//     RAII destructors, and no std::thread ever lives in these tests.
//   * Binary discovery: LLMP_BIN / LLMP_MOCKLLAMA env overrides, else
//     argv[0]-relative ./llmp and ./mockllama (everything builds flat).
//
// Every test using this needs a CUSTOM main calling itest::resolve_bins(argv[0])
// before any case runs (mockllama_proc.hpp contract).
#include <llmp/test/send_nosignal.hpp>
#include <sys/socket.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <llmp/http/client.hpp>
#include <llmp/json/json.hpp>
#include <llmp/util/time.hpp>

#include <llmp/test/test.hpp>

#include "../llamacpp/mockllama_proc.hpp"

namespace itest {

using mtest::chat_body;
using mtest::get_json;
using mtest::MockProc;
using llmp::json::Value;
using llmp::test::latency;
using llmp::test::wait_until;

// ---------------------------------------------------------- binary discovery --

inline std::string g_llmp_binary;

inline void resolve_bins(const char* argv0) {
  mtest::resolve_binary(argv0);  // mockllama: LLMP_MOCKLLAMA or ./mockllama
  if (const char* env = std::getenv("LLMP_BIN"); env && *env) {
    g_llmp_binary = env;
    return;
  }
  std::error_code ec;
  auto dir = std::filesystem::path(argv0).parent_path();
  auto cand = dir / "llmp";
  if (std::filesystem::exists(cand, ec)) {
    g_llmp_binary = cand.string();
    return;
  }
  cand = std::filesystem::current_path(ec) / "llmp";
  if (std::filesystem::exists(cand, ec)) g_llmp_binary = cand.string();
}

// One unique temp file path (RAII remove) — state files, llmp logs.
class TempPath {
 public:
  explicit TempPath(std::string_view tag) {
    static std::atomic<uint64_t> seq{0};
    path_ = (std::filesystem::temp_directory_path() /
             ("llmp-it-" + std::to_string(static_cast<long long>(::getpid())) + "-" +
              std::string(tag) + "-" + std::to_string(seq.fetch_add(1)) + ".json"))
                .string();
  }
  ~TempPath() {
    std::error_code ec;
    if (!path_.empty()) std::filesystem::remove(path_, ec);
  }
  TempPath(const TempPath&) = delete;
  TempPath& operator=(const TempPath&) = delete;
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

// ----------------------------------------------------------------- LmpProc ---
class LmpProc {
 public:
  explicit LmpProc(const std::vector<std::string>& args) : log_(TempPath("llmp-log")) {
    std::vector<std::string> all{g_llmp_binary};
    for (const auto& a : args) all.push_back(a);
    const int fd = ::open(log_.path().c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    const pid_t pid = ::fork();
    if (pid < 0) {
      ::close(fd);
      return;
    }
    if (pid == 0) {
      ::dup2(fd, STDOUT_FILENO);
      ::dup2(fd, STDERR_FILENO);
      if (fd > STDERR_FILENO) ::close(fd);
      std::vector<char*> argv;
      for (auto& s : all) argv.push_back(const_cast<char*>(s.c_str()));
      argv.push_back(nullptr);
      ::execv(g_llmp_binary.c_str(), argv.data());
      _exit(127);
    }
    ::close(fd);
    pid_ = pid;
    // Readiness: the banner line "listening on <host>:<port>" names the
    // EFFECTIVE bound port (bind-0 discovery — mockllama's stdout handshake,
    // llmp's banner equivalent, and it goes to STDERR via util::log Info).
    port_ = wait_for_port(std::chrono::seconds(15));
  }
  ~LmpProc() { kill_now(); }
  LmpProc(const LmpProc&) = delete;
  LmpProc& operator=(const LmpProc&) = delete;

  bool started() const { return pid_ > 0; }
  uint16_t port() const { return port_; }

  bool alive() const {
    if (pid_ <= 0) return false;
    int st = 0;
    const pid_t r = ::waitpid(pid_, &st, WNOHANG);
    if (r == pid_) {
      const_cast<LmpProc*>(this)->exited_ = true;
      const_cast<LmpProc*>(this)->status_ = st;
      return false;
    }
    return r == 0;
  }

  void kill_now() {
    if (pid_ > 0 && alive()) {
      ::kill(pid_, SIGKILL);
      int st = 0;
      ::waitpid(pid_, &st, 0);
    }
  }

  // SIGTERM without waiting: lets a scenario act WHILE llmp's §9 drain window
  // is open (release held work, observe queued waiters getting 503, …).
  void send_stop() {
    if (pid_ > 0) ::kill(pid_, SIGTERM);
  }
  // Wait for the process to exit after send_stop(); exit code, -1 on timeout.
  int wait_exit(int timeout_ms = 30000) {
    if (pid_ <= 0) return -1;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      if (!alive()) return exited_ ? WEXITSTATUS(status_) : -1;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return -1;
  }

  // SIGTERM → graceful §9 drain; returns the exit code (-1 on timeout).
  int terminate(int timeout_ms = 30000) {
    if (pid_ <= 0) return -1;
    send_stop();
    return wait_exit(timeout_ms);
  }

  std::string log_contents() const {
    std::ifstream in(log_.path(), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
  }

 private:
  static uint16_t parse_listening(const std::string& text) {
    const size_t at = text.find("listening on ");
    if (at == std::string::npos) return 0;
    const size_t colon = text.find(':', at);
    if (colon == std::string::npos) return 0;
    uint64_t port = 0;
    size_t i = colon + 1;
    for (; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i)
      port = port * 10 + static_cast<uint64_t>(text[i] - '0');
    if (i == colon + 1 || port > 65535 || port == 0) return 0;
    return static_cast<uint16_t>(port);
  }

  uint16_t wait_for_port(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      if (!alive()) return 0;  // died before the banner (config/listen error)
      const uint16_t p = parse_listening(log_contents());
      if (p != 0) return p;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return 0;
  }

  TempPath log_;
  pid_t pid_ = -1;
  bool exited_ = false;
  int status_ = 0;
  uint16_t port_ = 0;
};

// ------------------------------------------------------------------ RawConn --
// One HTTP/1.1 keep-alive connection, non-blocking-poll driven, decoded
// incrementally: head → status/headers, body → CL- or chunked-decoded bytes.
class RawConn {
 public:
  RawConn() = default;
  ~RawConn() { close(); }
  RawConn(const RawConn&) = delete;
  RawConn& operator=(const RawConn&) = delete;

  // Non-blocking connect bounded by a latency()-scaled deadline. A BLOCKING
  // ::connect on a saturated runner (proxy accept backlog full under the
  // 76-test flood) goes silent for the platform's full SYN-retry ladder:
  // macOS gives up at ~225 s — so a wedged test emits NO FAIL for four
  // minutes, and the ctest net (240 s) kills it milliseconds before the
  // kernel would have spoken. Every recorded tune_load kill time matches
  // k x (boot + ~225 s) + epsilon (240.18, 480.24, ~1920 macOS) — the
  // signature of a silent connect wedge, not a hung request. Bounding here
  // (one chokepoint, 15 suites benefit) converts the wedge into a named
  // REQUIRE failure at the test's own deadline.
  bool connect(uint16_t port, std::chrono::milliseconds timeout = latency(5000)) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return false;
    // Two-layer SIGPIPE masking (net.cpp §5 doctrine, ported for Linux):
    // macOS/BSD have SO_NOSIGPIPE per socket; Linux lacks it but honors
    // MSG_NOSIGNAL on send (LLMP_SEND_NOSIGNAL below). Without EITHER, a
    // write after the peer closed raises SIGPIPE and kills the test process
    // before any assertion can report (observed in test_smoke_bench). With
    // the mask, send() returns EPIPE and post() fails cleanly.
#if defined(SO_NOSIGPIPE)
    const int nosig = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof nosig);
#endif
    const int fl0 = ::fcntl(fd_, F_GETFL, 0);
    if (fl0 < 0) {
      close();
      return false;
    }
    if (::fcntl(fd_, F_SETFL, fl0 | O_NONBLOCK) < 0) {
      close();
      return false;
    }
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool ok = false;
    if (::connect(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) {
      ok = true;
    } else if (errno == EINPROGRESS || errno == EINTR || errno == EALREADY ||
               errno == EISCONN) {
      pollfd p{fd_, POLLOUT, 0};
      const int r = ::poll(&p, 1, static_cast<int>(timeout.count()));
      if (r > 0) {
        int err = EIO;
        socklen_t len = sizeof err;
        ok = ::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0;
      }
    }
    if (::fcntl(fd_, F_SETFL, fl0) < 0) ok = false;  // back to blocking
    if (!ok) {
      close();
      return false;
    }
    return true;
  }

  void close() {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

  // Sends a POST with Connection: keep-alive. Returns false on write failure.
  bool post(std::string_view path, std::string_view body,
            std::string_view extra_headers = {}) {
    if (!ensure_connected()) return false;
    std::string req = "POST ";
    req += path;
    req += " HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    req += extra_headers;  // e.g. "Authorization: Bearer …\r\n" (see get())
    req += "Content-Type: application/json\r\nContent-Length: ";
    req += std::to_string(body.size());
    req += "\r\nConnection: keep-alive\r\n\r\n";
    req += body;
    return send_all(req);
  }

  // GET with an optional raw header block ("Authorization: Bearer x\r\n").
  // The dashboard lane needs one: its credential rides in a header precisely so
  // it never lands in a URL (access logs, browser history, Referer), which means
  // a GET-only helper that cannot carry a header cannot test it at all.
  bool get(std::string_view path, std::string_view extra_headers = {}) {
    if (!ensure_connected()) return false;
    std::string req = "GET ";
    req += path;
    req += " HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    req += extra_headers;
    req += "Connection: keep-alive\r\n\r\n";
    return send_all(req);
  }

  // Reads until pred(body()) holds, framing completes, EOF, or timeout.
  // Returns the final pred result.
  bool await_body(const std::function<bool(const std::string&)>& pred,
                  std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      if (pred(body_)) return true;
      if (framing_done_ || eof_) return pred(body_);
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      if (left.count() <= 0) return false;
      read_slice(left);
    }
  }

  // Reads until the response head is in hand (status/headers usable).
  bool await_head(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!have_head_) {
      if (eof_) return false;
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      if (left.count() <= 0) return false;
      read_slice(left);
    }
    return true;
  }

  // Non-blocking read burst (poll(0) loop) — used to scan for completions.
  void pump(std::chrono::milliseconds idle_ms) {
    for (;;) {
      pollfd p{fd_, POLLIN, 0};
      const int r = ::poll(&p, 1, static_cast<int>(idle_ms.count()));
      if (r <= 0) return;
      if (!read_slice(idle_ms)) return;
      if (framing_done_) return;
    }
  }

  bool have_head() const { return have_head_; }
  int status() const { return status_; }
  bool done() const { return framing_done_; }
  bool saw_eof() const { return eof_; }
  bool is_connected() const { return fd_ >= 0; }
  const std::string& body() const { return body_; }

  // Reads until the framing terminates (0-chunk / CL satisfied / EOF).
  // Call BEFORE next_response() so no bytes of the finished response leak
  // into the next response's parse window.
  bool await_complete(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!framing_done_ && !eof_) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      if (left.count() <= 0) return framing_done_;
      read_slice(left);
    }
    return framing_done_ || eof_;
  }



  std::string header(std::string_view name) const {
    std::string want(name);
    for (auto& c : want) c = static_cast<char>(tolower((unsigned char)c));
    for (size_t i = 1; i < head_lines_.size(); ++i) {
      const std::string& line = head_lines_[i];
      const size_t colon = line.find(':');
      if (colon == std::string::npos) continue;
      std::string key = line.substr(0, colon);
      for (auto& c : key) c = static_cast<char>(tolower((unsigned char)c));
      if (key == want) {
        std::string v = line.substr(colon + 1);
        size_t b = v.find_first_not_of(" \t");
        if (b == std::string::npos) return std::string();
        size_t e = v.find_last_not_of(" \r\t");
        return v.substr(b, e - b + 1);
      }
    }
    return std::string();
  }

  // Keep-alive: forget this response, prepare for the next on the same conn.
  void next_response() {
    have_head_ = false;
    status_ = 0;
    head_lines_.clear();
    body_.clear();
    framing_done_ = false;
    eof_ = false;
    chunked_ = false;
    content_length_ = -1;
    head_done_ = false;
    chunk_len_ = kNeedSizeLine;
    // Any bytes buffered past the previous response stay in buf_ for parsing.
  }

 private:
  bool ensure_connected() {
    if (fd_ >= 0) return true;
    return false;  // connect() must have been called first
  }

  bool send_all(const std::string& req) {
    size_t sent = 0;
    while (sent < req.size()) {
      const ssize_t n =
          ::send(fd_, req.data() + sent, req.size() - sent, LLMP_SEND_NOSIGNAL);
      if (n <= 0) return false;
      sent += static_cast<size_t>(n);
    }
    return true;
  }

  // One poll+read; false when nothing was read (timeout / EOF / error).
  bool read_slice(std::chrono::milliseconds timeout) {
    pollfd p{fd_, POLLIN, 0};
    const int r = ::poll(&p, 1, static_cast<int>(timeout.count()));
    if (r < 0) {
      if (errno == EINTR) return false;
      eof_ = true;
      return false;
    }
    if (r == 0) return false;
    char buf[8192];
    const ssize_t n = ::read(fd_, buf, sizeof buf);
    if (n <= 0) {
      eof_ = true;  // EOF or error: the stream is over either way
      return false;
    }
    buf_.append(buf, static_cast<size_t>(n));
    parse();
    return true;
  }

  static bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
      if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    return true;
  }

  void parse() {
    size_t pos = 0;
    if (!head_done_) {
      // A previous chunked response's terminating "0\r\n\r\n" can leave its
      // trailer CRLF buffered before the next response on this keep-alive
      // connection. RFC 7230 §3.5 lets us ignore empty lines before the
      // status line, so drop them here.
      size_t skip = 0;
      while (buf_.size() >= skip + 2 && buf_[skip] == '\r' && buf_[skip + 1] == '\n')
        skip += 2;
      if (skip > 0) buf_.erase(0, skip);
      const size_t end = buf_.find("\r\n\r\n");
      if (end == std::string::npos) return;
      head_raw_ = buf_.substr(0, end);
      head_lines_.clear();
      size_t start = 0;
      for (;;) {
        const size_t nl = head_raw_.find("\r\n", start);
        head_lines_.push_back(head_raw_.substr(
            start, nl == std::string::npos ? std::string_view::npos : nl - start));
        if (nl == std::string::npos) break;
        start = nl + 2;
      }
      if (!head_lines_.empty() && head_lines_[0].size() >= 12)
        status_ = atoi(head_lines_[0].substr(9, 3).c_str());
      chunked_ = iequals(header("Transfer-Encoding"), "chunked");
      const std::string cl = header("Content-Length");
      content_length_ = cl.empty() ? -1 : atoll(cl.c_str());
      head_done_ = true;
      have_head_ = true;
      pos = end + 4;
    }
    for (;;) {
      const size_t pos_before = pos;      // progress is checked at the bottom
      const long need_before = chunk_len_;
      if (chunked_) {
        if (chunk_len_ == kNeedTrailer) {
          // A finished chunk's trailing CRLF, split across reads: those two bytes
          // are owed before any size line can be read, so there is nothing here
          // to act on yet.
          if (buf_.size() - pos < 2) break;
          pos += 2;
          chunk_len_ = kNeedSizeLine;
        }
        if (chunk_len_ == kNeedSizeLine) {
          const size_t nl = buf_.find("\r\n", pos);
          if (nl == std::string::npos) break;  // need the size line
          std::string line = buf_.substr(pos, nl - pos);
          const size_t semi = line.find(';');
          if (semi != std::string::npos) line = line.substr(0, semi);
          char* endp = nullptr;
          const long v = strtol(line.c_str(), &endp, 16);
          if (endp == line.c_str() || v < 0) { framing_done_ = true; break; }
          chunk_len_ = v;
          pos = nl + 2;
          if (chunk_len_ == 0) {  // terminating chunk: framing complete
            if (buf_.size() - pos >= 2) pos += 2;  // consume the empty trailer
            framing_done_ = true;
            break;
          }
        }
        if (chunk_len_ > 0) {
          const size_t avail = buf_.size() - pos;
          if (avail == 0) break;  // size known, payload not here yet
          const size_t take = avail < static_cast<size_t>(chunk_len_)
                                  ? avail
                                  : static_cast<size_t>(chunk_len_);
          body_.append(buf_, pos, take);
          pos += take;
          chunk_len_ -= static_cast<long>(take);
          if (chunk_len_ == 0) {
            // Chunk done: consume its trailing CRLF, or remember that it is owed.
            // Carrying that state as 0 made the next call fall between the two
            // branches above — the second way this loop could spin.
            if (buf_.size() - pos < 2) {
              chunk_len_ = kNeedTrailer;
              break;
            }
            pos += 2;
            chunk_len_ = kNeedSizeLine;
          }
        }
      } else {
        const size_t avail = buf_.size() - pos;
        body_.append(buf_, pos, avail);
        pos += avail;
        if (content_length_ >= 0 &&
            static_cast<long long>(body_.size()) >= content_length_)
          framing_done_ = true;
        break;
      }
      // Every branch above already leaves the loop when it cannot act; this makes
      // the promise STRUCTURAL instead of a property of each branch being
      // remembered in turn. "Need more bytes" — a size line whose CRLF has not
      // arrived, a payload that has not arrived, a chunk CRLF split down the
      // middle — has to reach the CALLER, because parse() runs inside
      // read_slice(): a loop that re-examines an unchanged cursor never returns,
      // so await_complete()'s absolute deadline is unreachable and the only thing
      // that stops the test is ctest's flat --timeout. That was #12:
      // test_tune_load killed at 240 s on macOS and on Linux, backtrace in
      // parse() over std::string::append, on every branch of the tree.
      if (pos == pos_before && chunk_len_ == need_before) break;
    }
    if (pos > 0) buf_.erase(0, pos);
  }

  static constexpr long kNeedSizeLine = -1;  // next thing to read is a chunk size
  static constexpr long kNeedTrailer = -2;   // chunk done, its CRLF not yet here

  int fd_ = -1;
  std::string buf_;          // raw, not yet parsed
  std::string head_raw_;
  std::vector<std::string> head_lines_;
  std::string body_;
  bool head_done_ = false;
  bool have_head_ = false;
  bool framing_done_ = false;
  bool eof_ = false;
  bool chunked_ = false;
  int status_ = 0;
  long long content_length_ = -1;
  // Chunked framing: >= 0 is the payload still owed by the current chunk, the
  // negatives are the states between chunks. Named because overloading one of
  // them is exactly how parse() found two ways to spin (see the loop's guard).
  long chunk_len_ = kNeedSizeLine;
};

// ---------------------------------------------------------------- /stats -----

// A dedicated-connection GET client for one port (probe surface, §8).
inline std::unique_ptr<llmp::http::Client> make_client_ptr(uint16_t port) {
  llmp::http::Client::Config cfg;
  cfg.host = "127.0.0.1";
  cfg.port = port;
  cfg.max_conns = 4;
  cfg.connect_timeout = llmp::util::Duration{2000};
  cfg.nonstream_read_timeout = llmp::util::Duration{15000};
  cfg.probe_timeout = llmp::util::Duration{3000};
  cfg.idle_reap = llmp::util::Duration{30000};
  return std::make_unique<llmp::http::Client>(cfg);
}

inline llmp::http::Client& stats_client(std::unique_ptr<llmp::http::Client>& c,
                                        uint16_t port) {
  if (!c) c = make_client_ptr(port);
  return *c;
}

// Parsed GET (Null Value on failure).
inline Value http_get_json(llmp::http::Client& c, std::string_view path) {
  return get_json(c, path);
}

inline Value stats(uint16_t port) {
  auto c = mtest::make_client(port);
  return get_json(c, "/stats");
}

inline const Value* stats_backend(const Value& stats_root, std::string_view name) {
  const Value& arr = stats_root.at("backends");
  if (!arr.is_array()) return nullptr;
  for (const Value& b : arr.elems())
    if (b.at("name").as_string("") == name) return &b;
  return nullptr;
}

// Numeric field with dotted path ("backends.0.active"); -1 when absent.
inline int64_t json_num(const Value& obj, std::string_view path) {
  const Value* v = &obj;
  while (!path.empty()) {
    const size_t dot = path.find('.');
    const auto seg = path.substr(0, dot);
    if (v->is_array()) {
      size_t idx = 0;
      for (char ch : seg) {
        if (ch < '0' || ch > '9') return -1;
        idx = idx * 10 + static_cast<size_t>(ch - '0');
      }
      if (idx >= v->size()) return -1;
      v = &v->at(idx);
    } else {
      v = &v->at(seg);
    }
    path = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
  }
  if (v->is_bool()) return v->as_bool() ? 1 : 0;
  if (v->is_number()) return static_cast<int64_t>(v->as_double());
  return -1;
}

// All llmp backends healthy in /stats?
inline bool all_backends_healthy(const Value& stats_root) {
  const Value& arr = stats_root.at("backends");
  if (!arr.is_array() || arr.size() == 0) return false;
  for (const Value& b : arr.elems())
    if (!b.at("healthy").as_bool(false)) return false;
  return true;
}

inline bool wait_backends_healthy(uint16_t port, std::chrono::milliseconds timeout) {
  std::unique_ptr<llmp::http::Client> c;
  return wait_until(
      [&] { return all_backends_healthy(http_get_json(stats_client(c, port), "/stats")); },
      timeout);
}

// mockllama control-plane helpers (control port).
inline int64_t state_int(llmp::http::Client& control, std::string_view key) {
  return get_json(control, "/control/state").at(key).as_int(-1);
}

inline void release_held(llmp::http::Client& control, int64_t n) {
  static_cast<void>(
      get_json(control, "/control/release?n=" + std::to_string(n)));
}

}  // namespace itest

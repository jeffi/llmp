#include <llmp/util/log.hpp>

#include <llmp/util/time.hpp>

#include <cstdio>
#include <mutex>
#include <string>

namespace llmp::util {
namespace {

// L5 — logger internal lock (llmp-spec §4.4): leaf, protects out/level/json
// and serializes whole-line writes so concurrent emitters never interleave.
struct LogState {
  std::mutex mtx;
  std::FILE* out = nullptr;    // null until log_init
  bool owns_file = false;      // true → FILE opened by us (close on re-init)
  int level = 2;               // LogLevel::Info
  bool json = false;
  bool inited = false;
  bool pre_init_warned = false;
};

LogState& state() {
  static LogState s;
  return s;
}

const char* level_name(LogLevel l) {  // lowercase: the CLI/JSON spelling
  switch (l) {
    case LogLevel::Error: return "error";
    case LogLevel::Warn:  return "warn";
    case LogLevel::Info:  return "info";
    case LogLevel::Debug: return "debug";
    case LogLevel::Trace: return "trace";
  }
  return "info";
}

const char* level_upper(LogLevel l) {  // human-line prefix
  switch (l) {
    case LogLevel::Error: return "ERROR";
    case LogLevel::Warn:  return "WARN";
    case LogLevel::Info:  return "INFO";
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Trace: return "TRACE";
  }
  return "INFO";
}

void append_json_string(std::string& o, std::string_view s) {
  for (const char c : s) {
    switch (c) {
      case '"':  o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\t': o += "\\t"; break;
      case '\r': o += "\\r"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char esc[8];
          std::snprintf(esc, sizeof esc, "\\u%04x",
                        static_cast<unsigned>(static_cast<unsigned char>(c)));
          o += esc;
        } else {
          o += c;  // UTF-8 passes through verbatim
        }
    }
  }
}

}  // namespace

std::optional<LogLevel> parse_log_level(std::string_view text) {
  if (text == "error" || text == "Error" || text == "ERROR") return LogLevel::Error;
  if (text == "warn" || text == "Warn" || text == "WARN") return LogLevel::Warn;
  if (text == "info" || text == "Info" || text == "INFO") return LogLevel::Info;
  if (text == "debug" || text == "Debug" || text == "DEBUG") return LogLevel::Debug;
  if (text == "trace" || text == "Trace" || text == "TRACE") return LogLevel::Trace;
  return std::nullopt;
}

void log_init(LogLevel level, std::string_view file_path, bool json) {
  // Production calls this exactly once at startup — there is no runtime
  // reconfiguration API (util.md §2). A repeated call replaces the
  // configuration; that path exists for tests only.
  auto& s = state();
  std::lock_guard<std::mutex> g(s.mtx);
  if (s.owns_file && s.out != nullptr) std::fclose(s.out);
  s.out = nullptr;
  s.owns_file = false;
  if (!file_path.empty()) {
    s.out = std::fopen(std::string(file_path).c_str(), "a");  // append, NO
                                                             // rotation (§2)
    if (s.out == nullptr) {
      std::fprintf(stderr, "llmp: cannot open log file '%.*s'; logging to stderr\n",
                   static_cast<int>(file_path.size()), file_path.data());
    } else {
      s.owns_file = true;
    }
  }
  if (s.out == nullptr) s.out = stderr;
  s.level = static_cast<int>(level);
  s.json = json;
  s.inited = true;
}

void log(LogLevel level, std::string_view module, std::string_view msg) {
  auto& s = state();
  std::lock_guard<std::mutex> g(s.mtx);
  if (!s.inited) {
    // Safe before init: buffers nothing, drops with one stderr warning
    // (util.md §2).
    if (!s.pre_init_warned) {
      s.pre_init_warned = true;
      std::fprintf(stderr, "llmp: log() before log_init — dropping log output\n");
    }
    return;
  }
  if (static_cast<int>(level) > s.level) return;

  const std::string ts = wall_clock_iso8601();
  std::string line;
  if (!s.json) {
    line.reserve(ts.size() + 16 + module.size() + msg.size());
    line += ts;
    line += ' ';
    line += level_upper(level);
    line += " [";
    line += module;
    line += "] ";
    line += msg;
    line += '\n';
  } else {
    // JSON mode: exactly one object per line (util.md §1).
    line = "{\"ts\":\"";
    append_json_string(line, ts);
    line += "\",\"level\":\"";
    line += level_name(level);
    line += "\",\"module\":\"";
    append_json_string(line, module);
    line += "\",\"msg\":\"";
    append_json_string(line, msg);
    line += "\"}\n";
  }
  // Single fwrite under L5 keeps concurrent lines whole.
  std::fwrite(line.data(), 1, line.size(), s.out);
  std::fflush(s.out);
}

}  // namespace llmp::util

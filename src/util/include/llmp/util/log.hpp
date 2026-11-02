#pragma once
#include <optional>
#include <string_view>

namespace llmp::util {

enum class LogLevel { Error=0, Warn=1, Info=2, Debug=3, Trace=4 };

std::optional<LogLevel> parse_log_level(std::string_view);
void log_init(LogLevel, std::string_view file_path /*""=stderr*/, bool json);
// Thread-safe; level+timestamp+[module] on stderr; JSON mode = one object per line.
void log(LogLevel, std::string_view module, std::string_view msg);

// Convenience macros capture the level (util.md §1). Formatting happens at the
// call site; llmp builds forbid <format>, so pass an already-formatted string.
#define LLMP_LOGINFO(mod, msg) ::llmp::util::log(::llmp::util::LogLevel::Info, mod, msg)

}  // namespace llmp::util

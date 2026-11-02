#pragma once
#include <optional>
#include <variant>

#include <llmp/util/options.hpp>

namespace llmp::util {

// Hand-written parser for the full CLI surface (llmp-spec §9).
// Supports: --flag, --key value, --key=value, repeatable --backend,
// --help / --version output strings.
struct ParseResult {
  // NOTE(m0): member named `value`; util.md §1 shows the variant anonymous.
  std::variant<Options, std::string /*error*/, int /*exit 0: help/version handled*/> value;
};

// The CLI parser is the only writer of Options in v1. `base` is the reserved
// --config-file hook point: flags apply onto a mutable Options in two phases
// (util.md §1).
ParseResult parse_args(int argc, char** argv, const Options& base = {});

// Parses --backend NAME=URL[,slots=N][,speed=F][,model=M] with strict messages.
std::optional<BackendOpt> parse_backend_spec(std::string_view);

}  // namespace llmp::util

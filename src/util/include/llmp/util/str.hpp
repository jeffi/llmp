#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <llmp/util/time.hpp>

namespace llmp::util {

// Small helpers only — resist a kitchen sink (util.md §1).
std::string_view trim(std::string_view);
std::vector<std::string_view> split(std::string_view, char sep);
bool iequals(std::string_view, std::string_view);
bool starts_with_ic(std::string_view, std::string_view);
bool ends_with_ic(std::string_view, std::string_view);
std::string to_lower(std::string_view);
std::string percent_decode(std::string_view);         // for backend URLs
bool parse_bool(std::string_view);                    // "1|0|true|false|yes|no"
bool parse_duration(std::string_view, Duration& out); // "120", "0.2", "1.5s", "5m",
                                          // "inf"; decimals in every form;
                                          // negative rejected except inf sentinel
bool parse_size(std::string_view, uint64_t& out);     // "64M", "1024"

// Constant-time byte equality for credential gates: no early exit on the first
// differing byte, so a wrong value's shared-prefix length is not recoverable
// by timing. The size check is an accepted leak (key length is not secret) —
// llmp-spec §2 pins credentials as a convenience gate, not a security
// boundary; this closes the cheap per-byte timing oracle only. Shared by every
// gate that compares a presented secret (API key set, dashboard token).
bool constant_time_equal(std::string_view a, std::string_view b);

}  // namespace llmp::util

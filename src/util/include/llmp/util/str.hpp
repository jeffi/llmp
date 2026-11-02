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

}  // namespace llmp::util

#pragma once
// llmp::http module-PRIVATE helpers shared by server.cpp and client.cpp.
// framing.cpp deliberately does NOT use this header: it is the shared-seam
// file of 00-infra §1.1 and stays self-contained (std + its own header only)
// so the future poll variant can reuse it verbatim (component-doctrine #5/#7).
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <llmp/http/message.hpp>

namespace llmp::http::detail {

// ASCII-only case-insensitive compare (header names/values are ASCII; bytes
// ≥ 0x80 compare by identity).
bool iequals(std::string_view a, std::string_view b);
bool starts_with_ic(std::string_view hay, std::string_view prefix);

// Strip OWS (SP/HTAB) from both ends — RFC 9110 §5.5 field-value folding.
std::string_view trim_ows(std::string_view v);

// Strict unsigned decimal: non-empty, digits only, no sign/space, no
// overflow. Rejects "+1", " 1", "1.0", "", "99999999999999999999".
bool parse_uint(std::string_view text, std::uint64_t& out);

// True when `token` appears as a comma-list member of a header value
// (case-insensitive, OWS between members ignored): used for
// Transfer-Encoding / Connection parsing (RFC 9110 §7.3.1).
bool token_list_contains(std::string_view value, std::string_view token);

// byte<->char views (std::byte and char are both byte-sized; this is the only
// reinterpret site in the module).
std::string_view view_of(std::span<const std::byte> bytes);
std::span<const std::byte> span_of(std::string_view text);
Bytes bytes_of(std::string_view text);
std::string string_of(const Bytes& bytes);

// Reason phrases for llmp-generated responses (RFC 9110 §13.1 subset).
std::string_view reason_phrase(int status);

// Append a decimal to a string without <format> (banned repo-wide).
void append_uint(std::string& out, std::uint64_t v);

// IMF-fixdate for the Date header every response carries (RFC 9110 §6.1:
// "A sender MUST generate a Date"). Uses gmtime_r + strftime in the C locale
// (llmp never calls setlocale), so it is locale-stable on both toolchains.
std::string http_date();

}  // namespace llmp::http::detail

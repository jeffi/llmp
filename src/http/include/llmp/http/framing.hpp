#pragma once
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <llmp/http/message.hpp>

namespace llmp::http {

// Byte-span codec shared by Server and Client (and the relay): feed bytes,
// get framing events — NO fd, NO timers, NO allocation policy. Standalone-
// compilable pure header (00-infra shared-seam manifest): the future poll
// variant reuses this file verbatim; the blocking transports around it are
// what diverge.
struct RequestLine { Method method; std::string target; /* path+query split
                      stays in Server */ std::string version; };
std::optional<RequestLine> parse_request_line(std::string_view);
std::optional<std::vector<std::pair<std::string, std::string>>>
                         parse_header_block(std::string_view);   // CRLF-pairs,
                                                      // obs-fold rejected
std::string serialize_request_line(Method, std::string_view target);
std::string serialize_status_line(int status, std::string_view reason);
std::optional<std::pair<int, std::string>>
                         parse_status_line(std::string_view); // response side
                         // (client parses backend heads); shared-seam file —
                         // the poll variant reuses THIS, no parallel parser
std::string serialize_headers(const Headers&);       // canonical CRLF block

class ChunkDecoder {                 // incremental chunked-decode:
 public:
  enum class Result { NeedMore, ChunkComplete, Malformed, Terminal };
  Result feed(std::span<const std::byte>, std::span<const std::byte>& out);
};                                   // extensions parsed+ignored; trailers
                                     // ignored; pinned byte-exact (1 MiB test)
std::string encode_chunk(std::span<const std::byte>);  // single-chunk framing
std::string encode_last_chunk();                       // 0-size terminator

}  // namespace llmp::http

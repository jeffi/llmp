#pragma once
#include <cstddef>
#include <cstdint>  // M2: ChunkDecoder state width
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
                                     // extensions parsed+ignored; trailers
                                     // ignored; pinned byte-exact (1 MiB test)
  // NOTE(M2): `out` views storage owned by the decoder and is valid until the
  // next feed(). Result is sticky — Malformed/Terminal repeat on every later
  // call, and bytes after the terminator are left to the caller's next
  // protocol unit.
  //
  // M2 storage note: a decoder that spans feed() calls needs state, which the
  // M0 stub declared none of. PRIVATE members only; no frozen signature and no
  // public surface changed.
 private:
  enum class St : unsigned char { Size, Data, DataCRLF, Trailer };
  St st_ = St::Size;
  bool cr_pending_ = false;     // mid-CRLF after a chunk's data
  bool failed_ = false;         // sticky Malformed
  bool done_ = false;           // sticky Terminal (last chunk consumed)
  std::uint64_t left_ = 0;      // bytes left in the current chunk
  std::string line_;            // partial size-line / trailer line
  std::vector<std::byte> out_;  // backing store for the `out` span
};
std::string encode_chunk(std::span<const std::byte>);  // single-chunk framing
std::string encode_last_chunk();                       // 0-size terminator

}  // namespace llmp::http

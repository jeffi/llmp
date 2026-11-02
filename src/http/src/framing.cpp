#include <llmp/http/framing.hpp>

#include <stdexcept>

namespace llmp::http {

std::optional<RequestLine> parse_request_line(std::string_view /*line*/) {
  throw std::logic_error("unimplemented: llmp::http::parse_request_line");
}
std::optional<std::vector<std::pair<std::string, std::string>>>
parse_header_block(std::string_view /*block*/) {
  throw std::logic_error("unimplemented: llmp::http::parse_header_block");
}
std::string serialize_request_line(Method /*m*/, std::string_view /*target*/) {
  throw std::logic_error("unimplemented: llmp::http::serialize_request_line");
}
std::string serialize_status_line(int /*status*/, std::string_view /*reason*/) {
  throw std::logic_error("unimplemented: llmp::http::serialize_status_line");
}
std::optional<std::pair<int, std::string>> parse_status_line(std::string_view /*line*/) {
  throw std::logic_error("unimplemented: llmp::http::parse_status_line");
}
std::string serialize_headers(const Headers& /*h*/) {
  throw std::logic_error("unimplemented: llmp::http::serialize_headers");
}
ChunkDecoder::Result ChunkDecoder::feed(std::span<const std::byte> /*in*/,
                                        std::span<const std::byte>& /*out*/) {
  throw std::logic_error("unimplemented: llmp::http::ChunkDecoder::feed");
}
std::string encode_chunk(std::span<const std::byte> /*bytes*/) {
  throw std::logic_error("unimplemented: llmp::http::encode_chunk");
}
std::string encode_last_chunk() {
  throw std::logic_error("unimplemented: llmp::http::encode_last_chunk");
}

}  // namespace llmp::http

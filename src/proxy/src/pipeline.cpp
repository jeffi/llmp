#include <llmp/proxy/pipeline.hpp>

#include <stdexcept>
#include <utility>

namespace llmp::proxy {

Pipeline::Pipeline(Deps deps) : deps_(std::move(deps)) {}

void Pipeline::handle(http::Request&& /*req*/, http::Server::Sink& /*sink*/) {
  throw std::logic_error("unimplemented: llmp::proxy::Pipeline::handle");
}

Classified classify(const http::Request& /*req*/) {
  throw std::logic_error("unimplemented: llmp::proxy::classify");
}
std::variant<json::Value, std::string> parse_body(const http::Request& /*req*/,
                                                  size_t /*max_json_bytes*/) {
  throw std::logic_error("unimplemented: llmp::proxy::parse_body");
}
void translate_reject(core::Reject /*reject*/, std::string_view /*detail*/,
                      int& /*status*/, json::Value& /*body*/) {
  throw std::logic_error("unimplemented: llmp::proxy::translate_reject");
}

}  // namespace llmp::proxy

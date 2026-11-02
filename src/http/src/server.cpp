#include <llmp/http/server.hpp>

#include <stdexcept>

namespace llmp::http {

void Server::Sink::write_head(int /*status*/, const Headers& /*h*/) {
  throw std::logic_error("unimplemented: llmp::http::Server::Sink::write_head");
}
void Server::Sink::write_chunk(std::span<const std::byte> /*bytes*/) {
  throw std::logic_error("unimplemented: llmp::http::Server::Sink::write_chunk");
}
void Server::Sink::finish() {
  throw std::logic_error("unimplemented: llmp::http::Server::Sink::finish");
}
bool Server::Sink::client_gone() const { return false; }
bool Server::Sink::probe_hangup() const { return false; }

bool Server::listen(std::string_view /*host*/, uint16_t /*port*/, std::string& /*err*/) {
  throw std::logic_error("unimplemented: llmp::http::Server::listen");
}
uint16_t Server::port() const { return 0; }  // M0 default: not listening
void Server::serve(const Handler& /*h*/) {
  throw std::logic_error("unimplemented: llmp::http::Server::serve");
}
void Server::stop() {
  throw std::logic_error("unimplemented: llmp::http::Server::stop");
}
void Server::set_limits(size_t /*max_header_bytes*/, size_t /*max_body_bytes*/,
                        int /*max_conns*/, Duration /*idle_timeout*/) {
  throw std::logic_error("unimplemented: llmp::http::Server::set_limits");
}
int Server::active_conns() const { return 0; }

}  // namespace llmp::http

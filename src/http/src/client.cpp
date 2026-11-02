#include <llmp/http/client.hpp>

#include <stdexcept>
#include <utility>

namespace llmp::http {

Client::Client(Config cfg) : cfg_(std::move(cfg)) {}

std::variant<Response, Client::Error> Client::post(std::string_view /*path*/,
                                                   const Headers& /*headers*/,
                                                   std::span<const std::byte> /*body*/) {
  throw std::logic_error("unimplemented: llmp::http::Client::post");
}
std::variant<Response, Client::Error> Client::probe(std::string_view /*path*/,
                                                    const Headers& /*headers*/) {
  throw std::logic_error("unimplemented: llmp::http::Client::probe");
}
std::variant<Response, Client::Error> Client::probe_post(std::string_view /*path*/,
                                                         const Headers& /*headers*/) {
  throw std::logic_error("unimplemented: llmp::http::Client::probe_post");
}
std::variant<Client::Stream, Client::Error> Client::post_stream(
    std::string_view /*path*/, const Headers& /*headers*/,
    std::span<const std::byte> /*body*/,
    std::function<bool(std::span<const std::byte>)> /*chunk_cb*/,
    const std::atomic<bool>& /*cancel_flag*/) {
  throw std::logic_error("unimplemented: llmp::http::Client::post_stream");
}
void Client::reap_idle(TimePoint /*now*/) {
  throw std::logic_error("unimplemented: llmp::http::Client::reap_idle");
}
size_t Client::busy_conns() const { return 0; }

}  // namespace llmp::http

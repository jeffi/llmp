#include <llmp/http/sse.hpp>

#include <stdexcept>
#include <utility>

namespace llmp::http {

void SseObserver::feed(std::span<const std::byte> /*bytes*/) {
  throw std::logic_error("unimplemented: llmp::http::SseObserver::feed");
}
void SseObserver::on_event(EventCb cb) { cb_ = std::move(cb); }
bool SseObserver::done_seen() const { return false; }

}  // namespace llmp::http

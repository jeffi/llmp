#include <llmp/llamacpp/adapter.hpp>

#include <stdexcept>

namespace llmp::llamacpp {

Adapter::Adapter(BackendId /*id*/, http::Client& /*client*/,
                 status::StatusSink* /*sink*/, util::LogLevel /*level*/) {}

bool Adapter::probe_health(util::TimePoint /*now*/, std::string& /*err*/) {
  throw std::logic_error("unimplemented: llmp::llamacpp::Adapter::probe_health");
}
std::optional<std::vector<std::string>> Adapter::refresh_models(std::string& /*err*/) {
  throw std::logic_error("unimplemented: llmp::llamacpp::Adapter::refresh_models");
}
std::optional<std::vector<SlotInfo>> Adapter::get_slots(std::string& /*err*/) {
  throw std::logic_error("unimplemented: llmp::llamacpp::Adapter::get_slots");
}
int Adapter::erase_idle_slots(std::string& /*err*/, util::TimePoint /*now*/) {
  throw std::logic_error("unimplemented: llmp::llamacpp::Adapter::erase_idle_slots");
}
uint64_t Adapter::erase_count() const { return 0; }
util::TimePoint Adapter::last_erase() const { return {}; }

}  // namespace llmp::llamacpp

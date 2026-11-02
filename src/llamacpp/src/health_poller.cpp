#include <llmp/llamacpp/adapter.hpp>

#include <stdexcept>

namespace llmp::llamacpp {

HealthPoller::HealthPoller(std::vector<Adapter*>& /*adapters*/,
                           core::Router& /*router*/, ModelRegistry& /*models*/,
                           const util::Options& /*opts*/) {}

void HealthPoller::tick(util::TimePoint /*now*/) {
  throw std::logic_error("unimplemented: llmp::llamacpp::HealthPoller::tick");
}

}  // namespace llmp::llamacpp

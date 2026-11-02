#include <llmp/core/policy.hpp>

#include <stdexcept>

namespace llmp::core {

StaticWeightPolicy::StaticWeightPolicy(const AffinityIndex& /*affinity*/,
                                       const util::Options& /*opts*/) {}

BackendId StaticWeightPolicy::affinity_target(const RouteRequest& /*req*/) const {
  throw std::logic_error("unimplemented: llmp::core::StaticWeightPolicy::affinity_target");
}
double StaticWeightPolicy::score(const Backend& /*b*/, const RouteRequest& /*req*/) const {
  throw std::logic_error("unimplemented: llmp::core::StaticWeightPolicy::score");
}

}  // namespace llmp::core

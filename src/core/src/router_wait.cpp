// THREADED BUILD ONLY (llmp-spec §4.4; 00-infra §1.1 shared-seam manifest):
// the blocking acquire() convenience over try_acquire() + ticket-local condvar
// (L8). The future poll variant links the kernel WITHOUT this TU.
#include <llmp/core/router.hpp>

#include <stdexcept>

namespace llmp::core {

std::variant<Lease, Reject> Router::acquire(const RouteRequest& /*req*/,
                                            util::Duration /*timeout*/,
                                            const CancelFn& /*cancel*/) {
  throw std::logic_error("unimplemented: llmp::core::Router::acquire");
}

}  // namespace llmp::core

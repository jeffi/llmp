#include <llmp/core/router.hpp>

#include <stdexcept>
#include <utility>

namespace llmp::core {

// --- Lease (move-only RAII; Router is the only maker — private ctor) --------
Lease::Lease(Router* router, BackendId id) : router_(router), id_(id), holds_(true) {}
Lease::Lease(Lease&& /*o*/) {
  throw std::logic_error("unimplemented: llmp::core::Lease::Lease(Lease&&)");
}
Lease& Lease::operator=(Lease&& /*o*/) {
  throw std::logic_error("unimplemented: llmp::core::Lease::operator=(Lease&&)");
}
Lease::~Lease() {
  // NOTE(m0): dtor is implicitly noexcept — throwing here would call
  // std::terminate, so the stub stays silent (release path lands at M2).
}
BackendId Lease::backend() const { return id_; }
Backend& Lease::backend_ref() const {
  throw std::logic_error("unimplemented: llmp::core::Lease::backend_ref");
}

// --- Router kernel -----------------------------------------------------------
Router::Router(BackendRegistry& reg, AffinityIndex& affinity, SelectionPolicy& policy,
               const util::Options& opts, status::StatusSink* sink,
               ResolutionSink* resolution)
    : reg_(reg), affinity_(affinity), policy_(policy), opts_(opts), sink_(sink),
      resolution_(resolution) {}

std::variant<Lease, TicketId, Reject> Router::try_acquire(const RouteRequest& /*req*/,
                                                          util::Duration /*timeout*/,
                                                          AdmitFn /*done*/) {
  throw std::logic_error("unimplemented: llmp::core::Router::try_acquire");
}
void Router::expire_ticket(TicketId /*id*/) {
  throw std::logic_error("unimplemented: llmp::core::Router::expire_ticket");
}
void Router::cancel_ticket(TicketId /*id*/, Reject /*why*/) {
  throw std::logic_error("unimplemented: llmp::core::Router::cancel_ticket");
}
void Router::begin_shutdown() {
  throw std::logic_error("unimplemented: llmp::core::Router::begin_shutdown");
}
void Router::release(BackendId /*backend*/, util::TimePoint /*now*/) {
  throw std::logic_error("unimplemented: llmp::core::Router::release");
}
void Router::on_health(BackendId /*backend*/, bool /*ok*/, std::string /*err*/,
                       util::TimePoint /*now*/) {
  throw std::logic_error("unimplemented: llmp::core::Router::on_health");
}
int Router::queued_total() const { return 0; }
int Router::queued_for(BackendId /*backend*/) const { return 0; }
std::vector<Router::BackendStats> Router::snapshot(util::TimePoint /*now*/) const {
  throw std::logic_error("unimplemented: llmp::core::Router::snapshot");
}
double Router::queued_oldest_age(util::TimePoint /*now*/) const {
  throw std::logic_error("unimplemented: llmp::core::Router::queued_oldest_age");
}

}  // namespace llmp::core

#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <llmp/core/backend.hpp>
#include <llmp/core/digest.hpp>
#include <llmp/core/session.hpp>
#include <llmp/status/events.hpp>
#include <llmp/util/options.hpp>
#include <llmp/util/time.hpp>

namespace llmp::core {

// NOTE(m0): forward declarations — SelectionPolicy lives in policy.hpp (which
// includes this header for RouteRequest); AffinityIndex in affinity.hpp.
// Router is fwd-declared here so Lease (above its definition) can name it.
class SelectionPolicy;
class AffinityIndex;
class Router;

struct RouteRequest { SessionKey session; const PromptDigest* digest;
                      std::string_view model; util::TimePoint now;
                      std::vector<BackendId> exclude; };  // retry blacklist (§7.3)
enum class Reject { QueueTimeout, NoHealthyBackend, Shutdown, BoundFull };
// BoundFull: at-enqueue policy rejection (§7.2; llmp-spec §5.2)

class Lease {                        // move-only RAII; ctor private (Router makes)
 public:
  Lease(Lease&&); Lease& operator=(Lease&&); ~Lease();
  BackendId backend() const; Backend& backend_ref() const;

 private:
  friend class Router;
  Lease(Router* router, BackendId id);
  Router* router_ = nullptr;
  BackendId id_ = 0;
  bool holds_ = false;               // moved-from Lease is inert (core.md §3)
};

using TicketId = uint64_t;           // == the §7.2 ticket number
// Completion fires EXACTLY ONCE per ticket with the final outcome; invoked
// on the thread that caused the transition, AFTER the core lock (L3) is
// released — AdmitFn must never run under L3 (it may re-enter Router).
using AdmitFn = std::function<void(std::variant<Lease, Reject>)>;

// Abort probe for the blocking wrapper — THREADED BUILD ONLY (llmp-spec
// §5.2; consumed by router_wait.cpp; the poll variant cancels tickets from
// events instead).
using CancelFn = std::function<bool()>;

class Router {          // ticket-first admission kernel (SHARED with the future
                       // poll variant); owns wait queues; sole mutator of
                       // Backend::active; kernel ops never block
 public:
  struct ResolutionSink { virtual void submit(std::function<void()>) = 0; };
  Router(BackendRegistry&, AffinityIndex&, SelectionPolicy&, const util::Options&,
         status::StatusSink* = nullptr, ResolutionSink* = nullptr);
  // ResolutionSink = SHARED ctor surface (poll core.md §2): nullptr ⇒ AdmitFn
  // fires inline at pass end on the causing thread (= the threaded law, §4.4).
  // Never blocks. Immediate Lease if admitted now; TicketId if queued (`done`
  // fires later — the only outcome channel for queued tickets; QueueTimeout
  // is ALWAYS a ticket outcome); immediate Reject ONLY for no-candidates-at-
  // enqueue cases (NoHealthyBackend/Shutdown, plus BoundFull when policy
  // Reject binds a full backend §7.2; done not called). Bound tickets:
  // per-backend FIFO, policy Wait|Spill|Reject per §7.2; unbound: single
  // global FIFO, re-scored every pass. `timeout` is recorded on the ticket —
  // nothing fires it by itself (see expire_ticket).
  std::variant<Lease, TicketId, Reject> try_acquire(const RouteRequest&,
                                                    util::Duration timeout,
                                                    AdmitFn done);
  // Timeout seam: resolves done(Reject::QueueTimeout) + EvQueueTimeout emit +
  // EvQueue leave; no-op if the ticket is already resolved.
  void expire_ticket(TicketId);
  // Idempotent; resolves done(why) + EvQueue(depth-1); FIRST RESOLVER WINS,
  // later resolution attempts are no-ops (§2 pass rule).
  void cancel_ticket(TicketId, Reject why);
  // Shutdown latch (both variants; app shutdown step ②): latches — new
  // try_acquire returns at-enqueue Reject::Shutdown and every queued ticket
  // is cancel_ticket(id, Shutdown). Idempotent.
  void begin_shutdown();
  // Blocking convenience — THREADED BUILD ONLY (separate TU `router_wait.cpp`;
  // the poll build compiles the kernel without it): try_acquire, and if
  // Ticket waits on a ticket-local condvar (L8, llmp-spec §4.4) in ≤ 250 ms
  // slices evaluating `cancel`. Returns the same variant the AdmitFn would
  // have received.
  std::variant<Lease, Reject> acquire(const RouteRequest&, util::Duration timeout,
                                      const CancelFn& cancel);
  void release(BackendId, util::TimePoint now);       // Lease dtor calls this
  // Health state machine (llmp-spec §7.4): Unknown|Healthy|Unhealthy per
  // backend, Unknown (pre-first-probe) is never a candidate. ok=false
  // transitions immediately: evict bindings, clear warm_holder, emit
  // EvBackendState + EvSessionEvicted(reason=BackendDown), and — policy Spill —
  // immediately re-decide bound waiters; policy Wait keeps them queued.
  void on_health(BackendId, bool ok, std::string err, util::TimePoint);
  int queued_total() const;  int queued_for(BackendId) const;
  // /stats snapshot (copies under lock):
  struct BackendStats { util::BackendOpt cfg; int active, queued; bool healthy;
                        std::string warm_holder, last_error;
                        util::TimePoint last_used, down_since;
                        double oldest_lease_age_s; };  // longest-held active
                        // lease on this backend, 0 if none (llmp-spec §5.3;
                        // Router records each lease's acquisition time)
  std::vector<BackendStats> snapshot(util::TimePoint) const;
  double queued_oldest_age(util::TimePoint) const;    // age of the head-of-queue
                       // waiter, global (llmp-spec §5.3 totals
                       // queued_oldest_age_s; pulled via C18)

 private:
  BackendRegistry& reg_;
  AffinityIndex& affinity_;
  SelectionPolicy& policy_;
  const util::Options& opts_;
  status::StatusSink* sink_;
  ResolutionSink* resolution_;
};

}  // namespace llmp::core

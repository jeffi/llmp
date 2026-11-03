// THREADED BUILD ONLY (llmp-spec §4.4; 00-infra §1.1 shared-seam manifest):
// the blocking acquire() convenience over try_acquire() + ticket-local condvar
// (L8). The future poll variant links the kernel WITHOUT this TU.
//
// TicketWait is the L8 protocol (llmp-spec §4.4): caller-owned, leaf lock,
// created/destroyed by the waiting thread only; the kernel fires the ticket's
// AdmitFn AFTER releasing L3, and only then takes L8 to store the outcome and
// notify — no notify is ever issued under L3, no lost wakeup (the slot is set
// before notify; the loop re-reads it every slice). The kernel TUs must not
// depend on anything here; this TU may take L8 only after L3 is released.
#include <llmp/core/router.hpp>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <variant>

namespace llmp::core {
namespace {

// L8 (llmp-spec §4.4): one per blocked acquire(). Leaf — never held across
// any Router/http/logging call.
struct TicketWait {
  std::mutex mtx;
  std::condition_variable cv;
  bool resolved = false;
  std::variant<Lease, Reject> outcome{Reject::Shutdown};  // placeholder value
};

constexpr util::Duration kSlice = std::chrono::milliseconds(250);  // §4.4 bound

}  // namespace

std::variant<Lease, Reject> Router::acquire(const RouteRequest& req,
                                            util::Duration timeout,
                                            const CancelFn& cancel) {
  auto shared = std::make_shared<TicketWait>();
  auto r = try_acquire(req, timeout, [shared](std::variant<Lease, Reject> out) {
    // Runs after L3 is released (kernel law) — the ONLY writer of the slot.
    {
      std::lock_guard<std::mutex> lk(shared->mtx);
      shared->outcome = std::move(out);
      shared->resolved = true;
    }
    shared->cv.notify_one();  // never under L3 (nor under L8, §4.4 hygiene)
  });

  if (auto* lease = std::get_if<Lease>(&r))
    return std::variant<Lease, Reject>{std::in_place_type<Lease>,
                                       std::move(*lease)};  // pass-through
  if (auto* rej = std::get_if<Reject>(&r)) return *rej;     // at-enqueue reject

  const TicketId id = std::get<TicketId>(r);
  for (;;) {
    // Re-check the outcome slot FIRST (admission between try_acquire and the
    // first wait, or between slices, must not be missed).
    {
      std::lock_guard<std::mutex> lk(shared->mtx);
      if (shared->resolved) return std::move(shared->outcome);
    }
    // Cancel probe FIRST within each slice: hangup/stop beats deadline when
    // both are true (outcome == Shutdown via cancel_ticket; a queued client
    // that hung up releases its ticket "promptly ... even with
    // --queue-timeout inf", llmp-spec §7.2). NOTE(M3): documented seam choice
    // — with the probe first, an already-expired deadline surfaces on the
    // next slice; the wrapper suite (wall-clock tests, test::latency slack)
    // never asserts on the exact expiry slice (exactness belongs to the
    // shared fake-clock suite, core.md §3).
    if (cancel && cancel()) {
      cancel_ticket(id, Reject::Shutdown);
      break;
    }
    if (!util::is_indefinite(timeout) &&
        util::now() - req.now >= timeout) {  // THE timeout seam (§5.2: fired
      expire_ticket(id);                     // by the wrapper, never the kernel)
      break;
    }
    std::unique_lock<std::mutex> lk(shared->mtx);
    shared->cv.wait_for(lk, kSlice);  // bounded slice: re-evaluates stop/hangup
    // Loop back: outcome re-checked at the top (no lost wakeup).
  }
  std::unique_lock<std::mutex> lk(shared->mtx);  // our own cancel/expire is
  shared->cv.wait(lk, [&] { return shared->resolved; });  // in-flight: settle
  return std::move(shared->outcome);
}

}  // namespace llmp::core

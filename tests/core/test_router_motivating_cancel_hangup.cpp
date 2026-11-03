// core.md §3 test_router_motivating_cancel_hangup — a queued ticket cancelled
// via cancel_ticket (the kernel-side drive of the hangup path) is REMOVED and
// the following waiter ADVANCES (no ticket hold). The CancelFn → cancel_ticket
// composition itself is wrapper-suite territory (test_acquire_wrapper).
#include "core_test.hpp"

#include <llmp/util/time.hpp>

#include <optional>
#include <variant>

using namespace coretest;
using llmp::util::indefinite;

TEST(cancelled_queued_ticket_releases_the_following_waiter) {
  Harness h;  // Wait
  const TimePoint t0 = t_at(1000);
  // Occupy every slot (deterministic scoring: jaguar, taddy-1, jaguar? — use
  // targeted occupancy: jaguar×2 excluded-taddies, taddies excluded-jaguar).
  std::vector<std::optional<Lease>> holds;
  std::vector<BackendId> no_taddies{h.id("taddy-1"), h.id("taddy-2")};
  std::vector<BackendId> no_jaguar{h.id("jaguar")};
  for (int i = 0; i < 2; ++i) {
    auto v = h.router_->try_acquire(h.req("hold-j" + std::to_string(i), t0, nullptr,
                                          no_taddies),
                                    indefinite(), {});
    holds.push_back(std::move(std::get<Lease>(v)));
  }
  for (int i = 0; i < 2; ++i) {
    auto v = h.router_->try_acquire(h.req("hold-t" + std::to_string(i), t0, nullptr,
                                          no_jaguar),
                                    indefinite(), {});
    holds.push_back(std::move(std::get<Lease>(v)));
  }
  CHECK_EQ(h.reg_->total_slots(), 4);

  // Two bound waiters queue on taddy-1 (FIFO: W1 head, W2 behind).
  const BackendId t1 = h.id("taddy-1");
  const auto d1 = digest_of(chat_body("hangup-w1"));
  const auto d2 = digest_of(chat_body("hangup-w2"));
  h.bind("W1", d1, t1, t0);
  h.bind("W2", d2, t1, t0);
  int w1_fires = 0, w2_fires = 0;
  std::optional<Lease> w2_lease;
  TicketId w1 = h.queue_with(
      h.req("W1", t0, &d1), indefinite(),
      [&](std::variant<Lease, Reject>) { ++w1_fires; });  // hangs up (no hold)
  h.queue_with(
      h.req("W2", t0, &d2), indefinite(),
      [&](std::variant<Lease, Reject> oc) {
        ++w2_fires;
        if (auto* l = std::get_if<Lease>(&oc)) w2_lease = std::move(*l);
      });
  (void)w1;
  CHECK_EQ(h.router_->queued_for(t1), 2);

  // W1's client hangs up → wrapper calls cancel_ticket(id, Shutdown) (§7.2):
  // W1 is REMOVED…
  h.router_->cancel_ticket(w1, Reject::Shutdown);
  CHECK_EQ(w1_fires, 1);
  CHECK_EQ(h.router_->queued_for(t1), 1);  // gone from the queue

  // …W2 does NOT advance yet (no capacity — cancel frees no slot)…
  CHECK_EQ(w2_fires, 0);

  // …the taddy-1 holder releases → W2 (now head) ADVANCES: the cancelled head
  // does not hold the FIFO.
  h.router_->release(t1, t_at(2000));
  CHECK_EQ(w2_fires, 1);
  REQUIRE(w2_lease.has_value());
  CHECK_EQ(w2_lease->backend(), t1);

  w2_lease.reset();
  h.router_->begin_shutdown();
}

TEST_MAIN()

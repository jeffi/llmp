// core.md §3 test_ticket_kernel_pass — the pass law (llmp-spec §4.4): (a) all
// AdmitFn of one pass fire AFTER the pass completes (callback observes the
// fully-applied post-pass state; threaded build additionally asserts L3 is
// not held — DEBUG_LOCK_ORDER covers that in the smoke suite); (b)
// cancel_ticket racing a pass from inside a callback resolves exactly once.
// Shared fake-clock kernel suite — NO threads, NO wall clock.
#include "core_test.hpp"

#include <llmp/util/time.hpp>

#include <functional>
#include <optional>
#include <variant>
#include <vector>

using namespace coretest;
using llmp::util::indefinite;

namespace {
constexpr int64_t kT0 = 1000;

// Occupy jaguar's BOTH slots deterministically (taddies blacklisted so the
// fillers cannot leak to them).
std::vector<std::optional<Lease>> hold_jaguar(Harness& h, TimePoint t) {
  std::vector<BackendId> no_taddies{h.id("taddy-1"), h.id("taddy-2")};
  std::vector<std::optional<Lease>> out;
  for (int i = 0; i < 2; ++i) {
    auto v = h.router_->try_acquire(h.req("hold-" + std::to_string(i), t, nullptr,
                                          no_taddies),
                                    indefinite(), {});
    out.push_back(std::move(std::get<Lease>(v)));
  }
  return out;
}

// Occupy slots until taddy-1 (np=1) is busy.
std::vector<std::optional<Lease>> fill_until_taddy1(Harness& h, TimePoint t) {
  std::vector<std::optional<Lease>> extra;
  while (h.active("taddy-1") == 0) {
    auto v = h.router_->try_acquire(h.req("fill", t), indefinite(), {});
    auto* l = std::get_if<Lease>(&v);
    REQUIRE(l != nullptr);  // capacity exists until all four slots are busy
    extra.push_back(std::move(*l));
  }
  return extra;
}
}  // namespace

TEST(all_admit_fns_of_one_pass_fire_after_the_pass_completes) {
  Harness h;  // Wait policy
  const TimePoint t0 = t_at(kT0);
  // jaguar (np=2) DOWN and idle; taddies full. Two waiters BOUND to jaguar
  // (Wait policy queues them despite the down state). Recovering jaguar makes
  // BOTH slots candidates in ONE pass → both admitted → both callbacks must
  // observe the FULLY-APPLIED post-pass state (queued==0, active==2).
  const BackendId jag = h.id("jaguar");
  h.router_->on_health(jag, false, "down", t0);
  auto x1 = h.router_->try_acquire(h.req("hold-t1", t0), indefinite(), {});
  auto x2 = h.router_->try_acquire(h.req("hold-t2", t0), indefinite(), {});
  Lease h1 = std::move(std::get<Lease>(x1));  // taddy-1
  Lease h2 = std::move(std::get<Lease>(x2));  // taddy-2
  const auto d1 = digest_of(chat_body("t1"));
  const auto d2 = digest_of(chat_body("t2"));
  h.bind("T1", d1, jag, t0);
  h.bind("T2", d2, jag, t0);

  int fired = 0;
  size_t queued_seen[2] = {99, 99};
  int active_seen[2] = {-1, -1};
  std::vector<std::optional<Lease>> held;  // keep admissions alive in cb
  auto cb = [&](std::variant<Lease, Reject> oc) {
    const int idx = fired < 2 ? fired : 1;
    ++fired;
    if (auto* l = std::get_if<Lease>(&oc)) held.push_back(std::move(*l));
    else CHECK(false && "both bound waiters must be admitted");
    queued_seen[idx] = static_cast<size_t>(h.router_->queued_for(jag));
    active_seen[idx] = h.active("jaguar");
  };
  TicketId q1 = h.queue_with(h.req("T1", t0, &d1), indefinite(), cb);
  TicketId q2 = h.queue_with(h.req("T2", t0, &d2), indefinite(), cb);
  CHECK(q1 > 0 && q2 > 0);
  CHECK_EQ(h.router_->queued_for(jag), 2);

  h.router_->on_health(jag, true, "up", t_at(kT0 + 100));  // ONE pass, two admits
  CHECK_EQ(fired, 2);
  CHECK_EQ(queued_seen[0], size_t{0});  // post-pass state inside FIRST callback
  CHECK_EQ(queued_seen[1], size_t{0});
  CHECK_EQ(active_seen[0], 2);
  CHECK_EQ(active_seen[1], 2);
}

TEST(callback_may_reenter_router_getting_a_fresh_higher_ticket) {
  Harness h;
  const TimePoint t0 = t_at(kT0);
  auto holds = hold_jaguar(h, t0);
  const BackendId jag = h.id("jaguar");
  const auto d = digest_of(chat_body("waiter"));
  h.bind("W", d, jag, t0);
  TicketId reentrant_ticket = 0;
  bool reentered = false;
  TicketId w = h.queue_with(
      h.req("W", t0, &d), indefinite(), [&](std::variant<Lease, Reject> oc) {
        CHECK(std::holds_alternative<Lease>(oc));
        // Re-enter DURING the callback phase (L3 already released): the fresh
        // ticket number is strictly higher — fairness preserved (§4.4/§7.2).
        reentered = true;
        auto r2 = h.router_->try_acquire(
            h.req("Y", t_at(kT0 + 100), nullptr,
                  {h.id("jaguar"), h.id("taddy-1"), h.id("taddy-2")}),
            indefinite(), {});
        if (auto* t = std::get_if<TicketId>(&r2)) reentrant_ticket = *t;
        else CHECK(false && "excluded-everything request must queue");
      });
  h.router_->release(jag, t_at(kT0 + 100));
  CHECK_TRUE(reentered);
  CHECK_TRUE(reentrant_ticket > w);  // fresh, HIGHER ticket number
}

TEST(cancel_ticket_from_inside_a_callback_resolves_exactly_once) {
  Harness h;
  const TimePoint t0 = t_at(kT0);
  auto extra = fill_until_taddy1(h, t0);  // taddy-1 (np=1) busy
  const BackendId t1 = h.id("taddy-1");
  const auto d1 = digest_of(chat_body("w1"));
  const auto d2 = digest_of(chat_body("w2"));
  h.bind("W1", d1, t1, t0);
  h.bind("W2", d2, t1, t0);
  int w2_fires = 0;
  Reject w2_why = Reject::QueueTimeout;
  TicketId w2_id = 0;  // declared first: W1's callback references it
  TicketId w1 = h.queue_with(h.req("W1", t0, &d1), indefinite(),
                             [&](std::variant<Lease, Reject> oc) {
                               CHECK(std::holds_alternative<Lease>(oc));
                               // Race the pass: cancel W2 from inside W1's
                               // callback. W2 was NOT admitted this pass (one
                               // slot), so the cancel wins and fires once.
                               h.router_->cancel_ticket(w2_id, Reject::Shutdown);
                             });
  w2_id = h.queue_with(
      h.req("W2", t0, &d2), indefinite(),
      [&](std::variant<Lease, Reject> oc) {
        ++w2_fires;
        w2_why = std::get<Reject>(oc);
      });
  (void)w1;
  h.router_->release(t1, t_at(kT0 + 100));
  CHECK_EQ(w2_fires, 1);  // exactly once despite racing the pass
  CHECK_EQ(static_cast<int>(w2_why), static_cast<int>(Reject::Shutdown));
  CHECK_EQ(h.router_->queued_total(), 0);
}

TEST(admitted_in_same_pass_cannot_be_cancelled_from_a_callback_first_wins) {
  // One pass admits TWO tickets: jaguar (np=2) is down with the taddies full,
  // so G1+G2 queue globally; jaguar's recovery makes BOTH its slots
  // candidates in a single pass. Cancelling G2 from inside G1's callback is a
  // NO-OP — G2's admission already won the race (first resolver wins, §4.4).
  Harness h;
  const TimePoint t0 = t_at(kT0);
  h.router_->on_health(h.id("jaguar"), false, "down", t0);
  auto x1 = h.router_->try_acquire(h.req("hold-t1", t0), indefinite(), {});
  auto x2 = h.router_->try_acquire(h.req("hold-t2", t0), indefinite(), {});
  Lease h1 = std::move(std::get<Lease>(x1));  // → taddy-1
  Lease h2 = std::move(std::get<Lease>(x2));  // → taddy-2
  int g2_fires = 0;
  bool g2_admitted = false;
  BackendId g2_backend = 0;
  TicketId g2_id = 0;
  std::optional<Lease> g1_held;  // declared before the lambdas that use it
  TicketId g1 = h.queue_with(h.req("G1", t0), indefinite(),
                             [&](std::variant<Lease, Reject> oc) {
                               // Hold G1's lease so the slot accounting stays
                               // intact for the duration of the pass's fires.
                               if (auto* l = std::get_if<Lease>(&oc))
                                 g1_held = std::move(*l);
                               h.router_->cancel_ticket(g2_id, Reject::Shutdown);
                             });
  g2_id = h.queue_with(h.req("G2", t0), indefinite(),
                       [&](std::variant<Lease, Reject> oc) {
                         ++g2_fires;
                         g2_admitted = std::holds_alternative<Lease>(oc);
                         if (auto* l = std::get_if<Lease>(&oc))
                           g2_backend = l->backend();
                       });
  (void)g1;
  h.router_->on_health(h.id("jaguar"), true, "up", t_at(kT0 + 100));
  CHECK_EQ(g2_fires, 1);   // exactly once…
  CHECK_TRUE(g2_admitted);  // …with the Lease, not the racing Shutdown
  CHECK_EQ(g2_backend, h.id("jaguar"));  // both waiters landed on recovered jaguar
}

TEST_MAIN()

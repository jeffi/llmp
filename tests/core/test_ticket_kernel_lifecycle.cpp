// core.md §3 test_ticket_kernel_lifecycle — AdmitFn EXACTLY ONCE per ticket
// across admit/cancel/expire interleavings; first resolver wins; at-enqueue
// Rejects never call done. Shared fake-clock kernel suite: NO threads, NO
// wall clock (00-infra §1.1).
#include "core_test.hpp"

#include <llmp/util/time.hpp>

#include <variant>

using namespace coretest;
using llmp::util::Duration;
using llmp::util::indefinite;

namespace {
constexpr int64_t kT0 = 1000;
}  // namespace

// Fill jaguar's 2 slots with bare leases (no bindings): the taddies stay free
// unless the test fills them too.
struct FullHouse {
  explicit FullHouse(Harness& h, TimePoint t, bool fill_taddies = true) {
    auto v1 = h.router_->try_acquire(h.req("hold-j1", t), indefinite(), {});
    l1 = std::move(std::get<Lease>(v1));
    auto v2 = h.router_->try_acquire(h.req("hold-j2", t), indefinite(), {});
    l2 = std::move(std::get<Lease>(v2));
    if (fill_taddies) {
      auto v3 = h.router_->try_acquire(h.req("hold-t1", t), indefinite(), {});
      lt1 = std::move(std::get<Lease>(v3));
      auto v4 = h.router_->try_acquire(h.req("hold-t2", t), indefinite(), {});
      lt2 = std::move(std::get<Lease>(v4));
    }
  }
  std::optional<Lease> l1, l2, lt1, lt2;  // Lease is move-only, no default ctor
};

TEST(admit_fn_fires_exactly_once_across_admit_cancel_expire) {
  Harness h;
  const TimePoint t0 = t_at(kT0);
  FullHouse all(h, t0);  // every slot busy, nothing queued

  TicketId t1 = 0, t2 = 0;
  CallLog log;
  auto r1 = h.acquire(h.req("S1", t0), indefinite(), &t1, &log);
  auto r2 = h.acquire(h.req("S2", t0), indefinite(), &t2, &log);
  CHECK(std::holds_alternative<TicketId>(r1));
  CHECK(std::holds_alternative<TicketId>(r2));
  CHECK_EQ(log.count(), size_t{0});  // queued ≠ resolved

  h.router_->release(h.id("taddy-1"), t_at(kT0 + 100));
  CHECK_EQ(log.count(), size_t{1});  // head admitted — exactly once so far
  CHECK_TRUE(log.at(0)->admitted);
  CHECK_EQ(log.at(0)->ticket, t1);

  h.router_->expire_ticket(t2);  // the other waiter times out
  CHECK_EQ(log.count(), size_t{2});
  CHECK_EQ(log.at(1)->ticket, t2);
  CHECK_EQ(static_cast<int>(log.at(1)->why), static_cast<int>(Reject::QueueTimeout));

  // LATER RESOLUTION ATTEMPTS ARE NO-OPS (first resolver wins):
  h.router_->expire_ticket(t1);   // t1 already admitted → no-op
  h.router_->cancel_ticket(t1, Reject::Shutdown);  // ditto
  h.router_->expire_ticket(t2);   // t2 already timed out → no-op
  h.router_->cancel_ticket(t2, Reject::Shutdown);  // ditto
  h.router_->expire_ticket(9999);  // unknown id → no-op
  CHECK_EQ(log.count(), size_t{2});

  h.router_->release(h.id("taddy-2"), t_at(kT0 + 200));  // slot frees…
  CHECK_EQ(log.count(), size_t{2});  // …no tickets left → AdmitFn never re-fires
}

TEST(cancel_ticket_idempotent_and_expire_after_admit_is_noop) {
  Harness h;
  const TimePoint t0 = t_at(kT0);
  FullHouse all(h, t0);

  TicketId t1 = 0;
  CallLog log;
  h.acquire(h.req("S1", t0), indefinite(), &t1, &log);

  h.router_->cancel_ticket(t1, Reject::Shutdown);
  CHECK_EQ(log.count(), size_t{1});
  CHECK_FALSE(log.at(0)->admitted);
  CHECK_EQ(static_cast<int>(log.at(0)->why), static_cast<int>(Reject::Shutdown));

  h.router_->cancel_ticket(t1, Reject::BoundFull);  // idempotent: no second fire
  h.router_->expire_ticket(t1);                     // cancel won: no-op
  CHECK_EQ(log.count(), size_t{1});

  h.router_->release(h.id("taddy-1"), t_at(kT0 + 100));
  CHECK_EQ(log.count(), size_t{1});  // cancelled ticket takes no release
}

TEST(at_enqueue_rejects_never_call_done) {
  const TimePoint t0 = t_at(kT0);
  // NoHealthyBackend: all backends Unhealthy → at-enqueue 503-class reject,
  // `done` never called (Unknown-everywhere behaves the same — pinned in
  // test_health_states::unknown_backends_are_never_candidates).
  {
    Harness h;
    for (Backend* b : h.reg_->all())
      h.router_->on_health(b->id, false, "down", t0);
    auto w = h.router_->try_acquire(
        h.req("S", t_at(kT0 + 10)), Duration(1000),
        [](std::variant<Lease, Reject>) { CHECK(false && "done must not fire"); });
    REQUIRE(std::holds_alternative<Reject>(w));
    CHECK_EQ(static_cast<int>(std::get<Reject>(w)),
             static_cast<int>(Reject::NoHealthyBackend));
  }
  // Shutdown: latched reject at-enqueue, done untouched, and queued tickets
  // resolved with Shutdown exactly once.
  {
    Harness h;
    FullHouse all(h, t0);
    CallLog log;
    TicketId t1 = 0;
    h.acquire(h.req("S1", t0), indefinite(), &t1, &log);
    h.router_->begin_shutdown();
    CHECK_EQ(log.count(), size_t{1});  // queued ticket flushed with Shutdown
    CHECK_EQ(static_cast<int>(log.at(0)->why), static_cast<int>(Reject::Shutdown));
    auto r = h.router_->try_acquire(
        h.req("S2", t0), Duration(1000),
        [](std::variant<Lease, Reject>) { CHECK(false && "done must not fire"); });
    REQUIRE(std::holds_alternative<Reject>(r));
    CHECK_EQ(static_cast<int>(std::get<Reject>(r)),
             static_cast<int>(Reject::Shutdown));
    h.router_->begin_shutdown();  // idempotent
    CHECK_EQ(log.count(), size_t{1});
  }
  // BoundFull: policy Reject + bound backend full → at-enqueue Reject, done
  // not called. (→ HTTP 429 + Retry-After: 1 is the proxy's translate_reject,
  // llmp-spec §7.2 — proxy M4 pins the mapping; core pins the value.)
  {
    Harness h(util::BoundFullPolicy::Reject);
    auto d = digest_of(chat_body("pin me"));
    h.bind("S1", d, h.id("taddy-1"), t0);  // S1's affinity target = taddy-1
    auto v0 = h.router_->try_acquire(h.req("fill-0", t0), indefinite(), {});
    Lease f0 = std::move(std::get<Lease>(v0));  // → jaguar (speed 2.0)
    auto v1 = h.router_->try_acquire(h.req("fill-1", t0), indefinite(), {});
    Lease f1 = std::move(std::get<Lease>(v1));  // jaguar 2/2=1.0 ties taddies
    // 1.0 → fewer active → a taddy takes it; occupy until taddy-1 is full.
    std::vector<Lease> keep;
    while (h.active("taddy-1") == 0) {
      auto vv = h.router_->try_acquire(h.req("fill-more", t0), indefinite(), {});
      auto* l = std::get_if<Lease>(&vv);
      REQUIRE(l != nullptr);  // there is capacity until all 4 slots fill
      keep.push_back(std::move(*l));  // destroyed before `h` (decl order)
    }
    CHECK_TRUE(h.active("taddy-1") > 0);
    auto r = h.router_->try_acquire(h.req("S1", t0, &d), Duration(1000),
                                    [](std::variant<Lease, Reject>) {
                                      CHECK(false && "done must not fire");
                                    });
    REQUIRE(std::holds_alternative<Reject>(r));
    CHECK_EQ(static_cast<int>(std::get<Reject>(r)),
             static_cast<int>(Reject::BoundFull));
  }
}

TEST(ticket_ids_are_one_monotonic_sequence_across_all_queues) {
  Harness h;  // Wait policy
  const TimePoint t0 = t_at(kT0);
  FullHouse all(h, t0);
  auto d = digest_of(chat_body("bound-me"));
  h.bind("SB", d, h.id("taddy-2"), t0);
  TicketId g1 = h.queue(h.req("G1", t0));
  TicketId b1 = h.queue(h.req("SB", t0, &d));  // bound FIFO
  TicketId g2 = h.queue(h.req("G2", t0));
  CHECK_TRUE(b1 > g1 && g2 > b1);  // ONE counter across global + bound (§7.2)
  CHECK_EQ(h.router_->queued_total(), 3);
  CHECK_EQ(h.router_->queued_for(h.id("taddy-2")), 1);
}

TEST_MAIN()

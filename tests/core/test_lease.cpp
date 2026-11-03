// core.md §3 test_lease — move semantics, exactly-once release (double-release
// impossible by construction — moved-from Lease is INERT), release drives the
// admission pass (a waiting ticket's AdmitFn fires with the freed slot).
#include "core_test.hpp"

#include <llmp/util/time.hpp>

#include <optional>
#include <variant>

using namespace coretest;
using llmp::util::indefinite;

namespace {
std::optional<Lease> take(std::variant<Lease, TicketId, Reject>& v) {
  auto* l = std::get_if<Lease>(&v);
  REQUIRE(l != nullptr);
  return std::move(*l);
}
}  // namespace

TEST(lease_backend_and_backend_ref) {
  Harness h;
  auto v = h.router_->try_acquire(h.req("S", t_at(1000)), indefinite(), {});
  auto l = take(v);
  CHECK_EQ(l->backend(), h.id("jaguar"));
  CHECK_EQ(l->backend_ref().id, h.id("jaguar"));
  CHECK_EQ(l->backend_ref().cfg.name, std::string("jaguar"));
  CHECK_EQ(h.active("jaguar"), 1);
}

TEST(move_transfers_ownership_moved_from_is_inert) {
  Harness h;
  auto v = h.router_->try_acquire(h.req("S", t_at(1000)), indefinite(), {});
  Lease a = std::move(*std::get_if<Lease>(&v));
  CHECK_EQ(h.active("jaguar"), 1);
  Lease b = std::move(a);  // move ctor: ownership transfers to b; a is INERT
  CHECK_EQ(b.backend(), h.id("jaguar"));
  {
    Lease c = std::move(b);  // one more transfer…
    CHECK_EQ(h.active("jaguar"), 1);
    // c is the SOLE owner here; a and b are shells. c's dtor at } releases
    // exactly once; the shells' dtors (scope end) must be no-ops.
  }
  CHECK_EQ(h.active("jaguar"), 0);  // exactly one release happened
  // The slot is truly free — re-acquire works. NOTE: S2 routes to a TADDY
  // (jaguar is warm-for-S within cache_reserve → ×0.25 penalty; §7.1), which
  // also proves jaguar's accounting stayed exactly at zero (no stuck active).
  auto w = h.router_->try_acquire(h.req("S2", t_at(2000)), indefinite(), {});
  auto l2 = take(w);
  CHECK_TRUE(l2->backend() != h.id("jaguar"));
  CHECK_EQ(h.active("jaguar"), 0);
  CHECK_EQ(h.active(l2->backend() == h.id("taddy-1") ? "taddy-1" : "taddy-2"), 1);
  l2.reset();
  CHECK_EQ(h.active("jaguar"), 0);
}

TEST(move_assign_releases_the_held_lease) {
  Harness h;
  const TimePoint t0 = t_at(1000);
  auto v1 = h.router_->try_acquire(
      h.req("S1", t0, nullptr, {h.id("taddy-1"), h.id("taddy-2")}), indefinite(), {});
  Lease jag = std::move(*std::get_if<Lease>(&v1));  // jaguar (only candidate)
  auto v2 = h.router_->try_acquire(
      h.req("S2", t0, nullptr, {h.id("taddy-2")}), indefinite(), {});
  Lease t1 = std::move(*std::get_if<Lease>(&v2));  // taddy-1
  CHECK_EQ(h.active("jaguar"), 1);
  CHECK_EQ(h.active("taddy-1"), 1);

  t1 = std::move(jag);  // t1's taddy-1 lease RELEASES; t1 now holds jaguar
  CHECK_EQ(h.active("taddy-1"), 0);
  CHECK_EQ(h.active("jaguar"), 1);
  CHECK_EQ(t1.backend(), h.id("jaguar"));
}

TEST(destructor_releases_and_drives_the_admission_pass) {
  Harness h;
  const TimePoint t0 = t_at(1000);
  // Occupy taddy-1, park a bound waiter, destroy the Lease → waiter admitted
  // with the freed slot (its AdmitFn fires with a Lease for taddy-1).
  std::vector<BackendId> only_t1{h.id("jaguar"), h.id("taddy-2")};
  auto v = h.router_->try_acquire(h.req("holder", t0, nullptr, only_t1),
                                  indefinite(), {});
  auto holder = take(v);
  const BackendId t1 = h.id("taddy-1");
  const auto d = digest_of(chat_body("lease-driven pass"));
  h.bind("W", d, t1, t0);
  bool admitted = false;
  BackendId backend = 0;
  std::optional<Lease> w_lease;
  h.queue_with(h.req("W", t0, &d), indefinite(),
               [&](std::variant<Lease, Reject> oc) {
                 if (auto* l = std::get_if<Lease>(&oc)) {
                   admitted = true;
                   backend = l->backend();
                   w_lease = std::move(*l);  // hold it
                 }
               });
  CHECK_FALSE(admitted);
  holder.reset();  // ~Lease → active-- + pass + AdmitFn(Lease)
  CHECK_TRUE(admitted);
  CHECK_EQ(backend, t1);
  CHECK_EQ(h.active("taddy-1"), 1);  // W's retained lease keeps the slot
}

TEST(exactly_once_release_across_mixed_paths) {
  Harness h;
  const TimePoint t0 = t_at(1000);
  // Two leases on jaguar (taddies excluded); one destroyed, one moved into an
  // optional then reset; net accounting must land exactly at 0 (never
  // negative, never stuck).
  std::vector<BackendId> only_jag{h.id("taddy-1"), h.id("taddy-2")};
  auto v1 = h.router_->try_acquire(h.req("A", t0, nullptr, only_jag), indefinite(), {});
  auto v2 = h.router_->try_acquire(h.req("B", t0, nullptr, only_jag), indefinite(), {});
  Lease a = std::move(*std::get_if<Lease>(&v1));
  auto b = take(v2);
  CHECK_EQ(h.active("jaguar"), 2);
  {
    Lease c = std::move(a);  // a inert; c is the sole owner…
  }                          // …releases exactly once here
  CHECK_EQ(h.active("jaguar"), 1);
  b.reset();  // optional-based release of the second lease
  CHECK_EQ(h.active("jaguar"), 0);
  // The moved-from `a` still exists inert until end of scope — its dtor must
  // be a no-op (jaguar stays at 0 after scope exit below).
}

TEST_MAIN()

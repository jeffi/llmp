// core.md §3 test_router_failover — unhealthy exclusion; bound ticket on an
// unhealthy backend TIMES OUT via expire_ticket (not spilled); reject-after-
// all-unhealthy grace window delivered as done(NoHealthyBackend); rejoin on
// on_health(ok). Fake clock only.
#include "core_test.hpp"

#include <llmp/util/time.hpp>

#include <optional>
#include <variant>

using namespace coretest;
using llmp::util::Duration;
using llmp::util::indefinite;

TEST(unhealthy_backend_excluded_from_candidates) {
  Harness h;
  const TimePoint t0 = t_at(1000);
  h.router_->on_health(h.id("jaguar"), false, "refused", t0);
  auto v = h.router_->try_acquire(h.req("S", t0), indefinite(), {});
  auto* l = std::get_if<Lease>(&v);
  REQUIRE(l != nullptr);
  CHECK_TRUE(l->backend() == h.id("taddy-1") || l->backend() == h.id("taddy-2"));
  CHECK_EQ(h.active("jaguar"), 0);
}

TEST(bound_ticket_on_unhealthy_backend_times_out_not_spilled) {
  Harness h;  // Wait policy: NO silent spill (core.md §2 / §7.3)
  const TimePoint t0 = t_at(1000);
  // Occupy taddy-1, then bind S there and queue it while healthy-full.
  std::vector<std::optional<Lease>> holds;
  std::vector<BackendId> only_t1{h.id("jaguar"), h.id("taddy-2")};
  auto v = h.router_->try_acquire(h.req("holder", t0, nullptr, only_t1),
                                  indefinite(), {});
  holds.push_back(std::move(std::get<Lease>(v)));
  const BackendId t1 = h.id("taddy-1");
  const auto d = digest_of(chat_body("stuck-on-t1"));
  h.bind("S", d, t1, t0);
  int fires = 0;
  Reject why = Reject::QueueTimeout;
  TicketId s_id = h.queue_with(h.req("S", t0, &d), indefinite(),
                               [&](std::variant<Lease, Reject> oc) {
                                 ++fires;
                                 why = std::get<Reject>(oc);
                               });
  CHECK_EQ(h.router_->queued_for(t1), 1);

  // taddy-1 DIES: the Wait waiter stays queued (never spilled elsewhere)…
  h.router_->on_health(t1, false, "died", t_at(2000));
  CHECK_EQ(fires, 0);
  CHECK_EQ(h.router_->queued_for(t1), 1);  // still bound, still waiting (§7.3)

  // …and times out via expire_ticket as QueueTimeout (§7.2: QueueTimeout is
  // ALWAYS a ticket outcome), never admitted to another backend.
  h.router_->expire_ticket(s_id);
  CHECK_EQ(fires, 1);
  CHECK_EQ(static_cast<int>(why), static_cast<int>(Reject::QueueTimeout));
  CHECK_EQ(h.active("taddy-1"), 1);  // holder still there; nothing leaked
  h.router_->begin_shutdown();
}

TEST(all_down_grace_window_releases_queue_with_nohealthybackend) {
  Harness h;
  const TimePoint t0 = t_at(1000);
  // Occupy EVERY slot so the waiter parks, then watch the world burn.
  std::vector<std::optional<Lease>> holds;
  auto total = [&] {
    return h.active("jaguar") + h.active("taddy-1") + h.active("taddy-2");
  };
  while (total() < h.reg_->total_slots()) {
    auto v = h.router_->try_acquire(h.req("hold-" + std::to_string(total()), t0),
                                    indefinite(), {});
    holds.push_back(std::move(std::get<Lease>(v)));
  }
  int fires = 0;
  Reject why = Reject::QueueTimeout;
  TicketId g = h.queue_with(h.req("W", t0), indefinite(),
                            [&](std::variant<Lease, Reject> oc) {
                              ++fires;
                              why = std::get<Reject>(oc);
                            });
  (void)g;

  // All backends fall: jaguar at 2000, taddy-2 at 3000 (LAST fall starts the
  // grace window), taddy-1 (holder, still active) at 4000 → all-down NOW;
  // EvAlert(all_backends_down) once (§2).
  h.router_->on_health(h.id("jaguar"), false, "x", t_at(2000));
  h.router_->on_health(h.id("taddy-2"), false, "x", t_at(3000));
  CHECK_EQ(fires, 0);  // not all down yet (taddy-1 healthy)
  h.sink_.clear();
  h.router_->on_health(h.id("taddy-1"), false, "x", t_at(4000));
  CHECK_EQ(fires, 0);  // all down, but grace window (health_interval 15 s) open
  CHECK_EQ(h.sink_.count<status::EvAlert>(), size_t{1});
  if (const auto* a = h.sink_.last<status::EvAlert>())
    CHECK_EQ(a->code, std::string("all_backends_down"));

  // Still queued before the window ends.
  auto pre = h.router_->try_acquire(h.req("new", t_at(14000)), Duration(100), {});
  CHECK(std::holds_alternative<Reject>(pre));  // NEW requests 503 immediately
  CHECK_EQ(fires, 0);

  // At last-fall + 15 s the grace expires: a kernel touch (here try_acquire's
  // clock, §7.4 seam) releases the parked waiter with NoHealthyBackend.
  auto late = h.router_->try_acquire(h.req("new2", t_at(19000)), Duration(100), {});
  CHECK(std::holds_alternative<Reject>(late));
  CHECK_EQ(fires, 1);  // ticket outcome — not QueueTimeout
  CHECK_EQ(static_cast<int>(why), static_cast<int>(Reject::NoHealthyBackend));
  CHECK_EQ(h.router_->queued_total(), 0);
}

TEST(rejoin_on_health_ok_admits_again_as_cold_backend) {
  Harness h;
  const TimePoint t0 = t_at(1000);
  const BackendId jag = h.id("jaguar");
  // S1 gets jaguar warm…
  auto v1 = h.router_->try_acquire(h.req("S1", t0), indefinite(), {});
  std::optional<Lease> l1 = std::move(std::get<Lease>(v1));
  CHECK_EQ(l1->backend(), jag);
  CHECK_TRUE(h.has_warm("jaguar"));
  // …jaguar dies (warm cleared, bindings gone — pinned in test_health_states):
  h.router_->on_health(jag, false, "died", t_at(2000));
  CHECK_FALSE(h.has_warm("jaguar"));
  // Occupy both taddies while jaguar is down:
  std::vector<BackendId> no_jaguar{jag};
  std::vector<std::optional<Lease>> holds;
  for (int i = 0; i < 2; ++i) {
    auto v = h.router_->try_acquire(h.req("hold" + std::to_string(i), t_at(2500),
                                          nullptr, no_jaguar),
                                    indefinite(), {});
    holds.push_back(std::move(std::get<Lease>(v)));
  }
  // Rejoin: healthy and COLD — a different session scores full speed (no
  // residual warm reservation for S1, §7.4) and routing to jaguar works.
  h.router_->on_health(jag, true, "up", t_at(3000));
  StaticWeightPolicy pol(*h.aff_, h.opts_);
  const double s = pol.score(*h.backend("jaguar"), h.req("S3", t_at(3000)));
  CHECK_EQ(s, 1.0);  // 2.0 speed / (S1's active slot + 1) with NO warm penalty
  auto v3 = h.router_->try_acquire(h.req("S3", t_at(3000)), indefinite(), {});
  auto* l3 = std::get_if<Lease>(&v3);
  REQUIRE(l3 != nullptr);
  CHECK_EQ(l3->backend(), jag);
}

TEST_MAIN()

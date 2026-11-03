// core.md §3 test_health_states — Unknown never a candidate; immediate
// Healthy→Unhealthy incl. binding eviction (reason BackendDown), warm_holder
// cleared, EvSessionEvicted + EvBackendState emitted; Spill re-decides bound
// waiters on the down event; recovery re-admits as COLD; down_since present in
// snapshot; oldest_lease_age_s / queued_oldest_age advance on the fake clock
// (§5.3 gauges). Fake clock only.
#include "core_test.hpp"

#include <llmp/util/time.hpp>

#include <chrono>
#include <optional>
#include <variant>

using namespace coretest;
using llmp::util::Duration;
using llmp::util::indefinite;

TEST(unknown_backends_are_never_candidates) {
  Harness h(util::BoundFullPolicy::Wait, /*probe=*/false);
  // Pre-first-probe: try_acquire → NoHealthyBackend (§7.4 "loading model").
  auto v = h.router_->try_acquire(h.req("S", t_at(1000)), indefinite(), {});
  REQUIRE(std::holds_alternative<Reject>(v));
  CHECK_EQ(static_cast<int>(std::get<Reject>(v)),
           static_cast<int>(Reject::NoHealthyBackend));
  // First successful probe unlocks routing.
  h.router_->on_health(h.id("jaguar"), true, "ready", t_at(1100));
  auto w = h.router_->try_acquire(h.req("S", t_at(1200)), indefinite(), {});
  auto* l = std::get_if<Lease>(&w);
  REQUIRE(l != nullptr);
  CHECK_EQ(l->backend(), h.id("jaguar"));  // the only known-healthy backend
}

TEST(healthy_to_unhealthy_is_immediate_with_full_side_effects) {
  Harness h;
  const TimePoint t0 = t_at(1000);
  const BackendId t1 = h.id("taddy-1");
  auto v = h.router_->try_acquire(h.req("S", t0, nullptr, {h.id("jaguar"),
                                                           h.id("taddy-2")}),
                                  indefinite(), {});
  std::optional<Lease> l = std::move(std::get<Lease>(v));
  const auto d = digest_of(chat_body("bound session"));
  h.bind("S", d, t1, t0);
  h.aff_->add_ref("S");  // in-flight lease ref: eviction drops refs too (§2)
  CHECK_TRUE(h.has_warm("taddy-1"));
  h.sink_.clear();

  h.router_->on_health(t1, false, "connect refused", t_at(2000));

  // Immediate — no consecutive-failure counter (§7.4):
  CHECK_EQ(static_cast<int>(h.backend("taddy-1")->health),
           static_cast<int>(HealthState::Unhealthy));
  // warm_holder cleared (§7.4):
  CHECK_FALSE(h.has_warm("taddy-1"));
  // Bindings evicted with reason BackendDown — refs included (§2):
  CHECK_EQ(h.notices.size(), size_t{1});
  CHECK_EQ(static_cast<int>(h.notices[0].reason),
           static_cast<int>(llmp::core::EvictReason::BackendDown));
  CHECK_EQ(h.notices[0].session_id, std::string("S"));
  CHECK_EQ(h.aff_->size(), size_t{0});
  // Events: EvBackendState + EvSessionEvicted(backend_down) (§2):
  const auto* bs = h.sink_.last<status::EvBackendState>();
  REQUIRE(bs != nullptr);
  CHECK_FALSE(bs->healthy);
  CHECK_EQ(bs->name, std::string("taddy-1"));
  const auto* se = h.sink_.last<status::EvSessionEvicted>();
  REQUIRE(se != nullptr);
  CHECK_EQ(se->reason, std::string("backend_down"));
  CHECK_EQ(se->backend, std::string("taddy-1"));  // resolved via Router wiring
}

TEST(spill_policy_redecides_bound_waiters_on_down) {
  Harness h(util::BoundFullPolicy::Spill);
  const TimePoint t0 = t_at(1000);
  const BackendId t2 = h.id("taddy-2");
  // Fill every slot; bind W to taddy-2 and park it (Spill, no candidates).
  std::vector<std::optional<Lease>> holds;
  auto total = [&] {
    return h.active("jaguar") + h.active("taddy-1") + h.active("taddy-2");
  };
  while (total() < h.reg_->total_slots()) {
    auto v = h.router_->try_acquire(h.req("hold-" + std::to_string(total()), t0),
                                    indefinite(), {});
    holds.push_back(std::move(std::get<Lease>(v)));
  }
  const auto d = digest_of(chat_body("spill me"));
  h.bind("W", d, t2, t0);
  int fires = 0;
  BackendId admitted_to = 0;
  TicketId wid = h.queue_with(h.req("W", t0, &d), indefinite(),
                              [&](std::variant<Lease, Reject> oc) {
                                ++fires;
                                if (auto* l = std::get_if<Lease>(&oc))
                                  admitted_to = l->backend();
                              });
  (void)wid;
  CHECK_EQ(h.router_->queued_total(), 1);

  // taddy-2 DIES → the bound waiter is RE-DECIDED immediately (core.md §2).
  // Nothing else is free, so it lands in the GLOBAL FIFO (not Reject, not the
  // dead bound queue):
  h.router_->on_health(t2, false, "died", t_at(2000));
  CHECK_EQ(fires, 0);
  CHECK_EQ(h.router_->queued_for(t2), 0);   // left the dead backend's queue
  CHECK_EQ(h.router_->queued_total(), 1);   // still waiting — global

  // …and the next release of ANY backend admits it (unbound re-scoring):
  h.router_->release(h.id("jaguar"), t_at(3000));
  CHECK_EQ(fires, 1);
  CHECK_TRUE(admitted_to != t2);
  if (fires == 1) {
    // hold the lease until end for slot accounting sanity
  }
  h.router_->begin_shutdown();
}

TEST(spill_waiter_redecides_onto_a_recovered_backend) {
  // Spill's bound waiters live in the GLOBAL queue (§7.2), so "re-decide" for
  // them == §7.1 re-scoring on every wake: the moment a healthy alternative
  // appears — here a recovery event — the waiter lands on it.
  Harness h(util::BoundFullPolicy::Spill);
  const TimePoint t0 = t_at(1000);
  const BackendId t2 = h.id("taddy-2");
  h.router_->on_health(h.id("jaguar"), false, "down", t0);
  // Occupy both taddies; W bound to taddy-2: Spill scoring (jaguar down,
  // taddy-1 full, taddy-2 bound-full) → no candidate → GLOBAL FIFO.
  std::vector<std::optional<Lease>> holds;
  std::vector<BackendId> no_jaguar{h.id("jaguar")};
  for (int i = 0; i < 2; ++i) {
    auto v = h.router_->try_acquire(h.req("hold" + std::to_string(i), t0, nullptr,
                                          no_jaguar),
                                    indefinite(), {});
    holds.push_back(std::move(std::get<Lease>(v)));
  }
  const auto d = digest_of(chat_body("spill now"));
  h.bind("W", d, t2, t0);
  int fires = 0;
  BackendId admitted_to = 0;
  h.queue_with(h.req("W", t0, &d), indefinite(),
               [&](std::variant<Lease, Reject> oc) {
                 ++fires;
                 if (auto* l = std::get_if<Lease>(&oc)) admitted_to = l->backend();
               });
  CHECK_EQ(fires, 0);
  // jaguar RECOVERS (idle): the pass re-decides W onto it immediately — fires
  // inside on_health.
  h.router_->on_health(h.id("jaguar"), true, "up", t_at(2000));
  CHECK_EQ(fires, 1);
  CHECK_EQ(admitted_to, h.id("jaguar"));
  h.router_->begin_shutdown();
}

TEST(down_since_in_snapshot_and_cleared_on_rejoin) {
  Harness h;
  const BackendId jag = h.id("jaguar");
  h.router_->on_health(jag, false, "kaboom", t_at(5000));
  auto snap = h.router_->snapshot(t_at(6000));
  REQUIRE(snap.size() == 3);
  const auto& j = snap[0];
  CHECK_EQ(j.cfg.name, std::string("jaguar"));
  CHECK_FALSE(j.healthy);
  CHECK_EQ(j.down_since, t_at(5000));  // §5.3 down_since surfaced
  CHECK_EQ(j.last_error, std::string("kaboom"));
  h.router_->on_health(jag, true, "up", t_at(7000));
  snap = h.router_->snapshot(t_at(8000));
  CHECK_TRUE(snap[0].healthy);
  CHECK_EQ(snap[0].down_since, util::TimePoint{});  // cleared on rejoin
  CHECK(snap[0].last_error.empty());
}

TEST(gauges_oldest_lease_and_queue_age_advance_on_fake_clock) {
  Harness h;
  const TimePoint t0 = t_at(1000);
  CHECK_EQ(h.router_->queued_oldest_age(t0), -1.0);  // no waiters → sentinel
  auto v = h.router_->try_acquire(h.req("S", t0), indefinite(), {});
  std::optional<Lease> l = std::move(std::get<Lease>(v));  // held since t0
  for (int i = 1; i <= 3; ++i) {
    auto snap = h.router_->snapshot(t_at(1000 + i * 1000));
    const auto& j = snap[0];  // S landed on jaguar
    CHECK_EQ(j.oldest_lease_age_s, static_cast<double>(i));  // §5.3 gauge
    CHECK_EQ(snap[1].oldest_lease_age_s, 0.0);               // no lease → 0
    CHECK_EQ(snap[2].oldest_lease_age_s, 0.0);
  }
  // Park a head-of-queue waiter (fill the rest), then age the queue gauge.
  auto total = [&] {
    return h.active("jaguar") + h.active("taddy-1") + h.active("taddy-2");
  };
  std::vector<std::optional<Lease>> holds;
  while (total() < h.reg_->total_slots()) {
    auto hv = h.router_->try_acquire(h.req("hold-" + std::to_string(total()), t0),
                                     indefinite(), {});
    holds.push_back(std::move(std::get<Lease>(hv)));
  }
  TicketId w = h.queue_with(h.req("waiter", t_at(2500)), indefinite(),
                            [](std::variant<Lease, Reject>) {});
  (void)w;
  CHECK_EQ(h.router_->queued_oldest_age(t_at(4500)), 2.0);  // waited 2000 ms
  h.router_->begin_shutdown();
}

TEST(all_down_alert_emits_once_per_entry_into_all_down) {
  Harness h;
  h.sink_.clear();
  for (Backend* b : h.reg_->all())
    h.router_->on_health(b->id, false, "x", t_at(2000));
  CHECK_EQ(h.sink_.count<status::EvAlert>(), size_t{1});  // ONCE on entry
  for (Backend* b : h.reg_->all())                        // re-probes: no-op
    h.router_->on_health(b->id, false, "x", t_at(2100));
  CHECK_EQ(h.sink_.count<status::EvAlert>(), size_t{1});  // no repeats
  // Recovery (no recovery alert — implicit via EvBackendState, core.md §2)…
  h.sink_.clear();
  h.router_->on_health(h.id("jaguar"), true, "up", t_at(3000));
  CHECK_EQ(h.sink_.count<status::EvAlert>(), size_t{0});
  CHECK_EQ(h.sink_.count<status::EvBackendState>(), size_t{1});
  // …and going all-down AGAIN alerts once more:
  for (Backend* b : h.reg_->all())
    h.router_->on_health(b->id, false, "x", t_at(4000));
  CHECK_EQ(h.sink_.count<status::EvAlert>(), size_t{1});
}

TEST_MAIN()

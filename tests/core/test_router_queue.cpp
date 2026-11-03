// core.md §3 test_router_queue — former blocked-call scenarios, ticket-driven:
// bound FIFO order, global FIFO with re-scoring, QueueTimeout at EXACT fake
// time via expire_ticket, indefinite + cancel, head-of-queue no-barging,
// bound-owns-its-releases, spill-with-no-candidate → global FIFO, warm refresh
// on release, and the exclude (retry blacklist) filter. Fake clock only.
#include "core_test.hpp"

#include <llmp/util/time.hpp>

#include <optional>
#include <variant>
#include <vector>

using namespace coretest;
using llmp::util::indefinite;

namespace {
constexpr int64_t kT0 = 1000;

// Occupy slots until `name` is full (deterministic scoring fills jaguar first).
std::vector<std::optional<Lease>> fill_until(Harness& h, const char* name,
                                             TimePoint t) {
  std::vector<std::optional<Lease>> extra;
  while (h.active(name) < h.backend(name)->cfg.slots) {
    auto v = h.router_->try_acquire(h.req(std::string("fill-") + name, t),
                                    indefinite(), {});
    auto* l = std::get_if<Lease>(&v);
    REQUIRE(l != nullptr);  // capacity exists until everything is busy
    extra.push_back(std::move(*l));
  }
  return extra;
}

// Occupy EVERY slot in the harness (jaguar 2 + taddy-1 + taddy-2 = 4).
std::vector<std::optional<Lease>> fill_all(Harness& h, TimePoint t) {
  std::vector<std::optional<Lease>> extra;
  auto total = [&] {
    return h.active("jaguar") + h.active("taddy-1") + h.active("taddy-2");
  };
  while (total() < h.reg_->total_slots()) {
    auto v = h.router_->try_acquire(h.req("fill-all-" + std::to_string(total()), t),
                                    indefinite(), {});
    auto* l = std::get_if<Lease>(&v);
    REQUIRE(l != nullptr);
    extra.push_back(std::move(*l));
  }
  return extra;
}
}  // namespace

TEST(bound_wait_admitted_exactly_on_release_fifo_order_across_two_waiters) {
  Harness h;  // Wait
  const TimePoint t0 = t_at(kT0);
  auto extra = fill_until(h, "taddy-1", t0);
  const BackendId t1 = h.id("taddy-1");
  const auto d2 = digest_of(chat_body("s2"));
  const auto d3 = digest_of(chat_body("s3"));
  h.bind("S2", d2, t1, t0);
  h.bind("S3", d3, t1, t0);
  std::optional<Lease> s2_lease, s3_lease;  // admitted leases held by the test
  int s2_fires = 0, s3_fires = 0;
  TicketId a = h.queue_with(
      h.req("S2", t0, &d2), indefinite(),
      [&](std::variant<Lease, Reject> oc) {
        ++s2_fires;
        if (auto* l = std::get_if<Lease>(&oc)) {
          CHECK_EQ(l->backend(), t1);
          s2_lease = std::move(*l);
        }
      });
  TicketId b = h.queue_with(
      h.req("S3", t0, &d3), indefinite(),
      [&](std::variant<Lease, Reject> oc) {
        ++s3_fires;
        if (auto* l = std::get_if<Lease>(&oc)) {
          CHECK_EQ(l->backend(), t1);
          s3_lease = std::move(*l);
        }
      });
  CHECK(a < b);
  CHECK_EQ(s2_fires + s3_fires, 0);

  h.router_->release(t1, t_at(kT0 + 100));  // holder frees taddy-1
  CHECK_EQ(s2_fires, 1);  // admitted EXACTLY on the release…
  CHECK_EQ(s3_fires, 0);  // …S3 (later ticket) still waits: FIFO order
  CHECK_EQ(h.active("taddy-1"), 1);

  s2_lease.reset();  // S2 finishes → its release drives S3's admission
  CHECK_EQ(s3_fires, 1);
  CHECK_EQ(h.active("taddy-1"), 1);
  s3_lease.reset();
  CHECK_EQ(h.router_->queued_for(t1), 0);
}

TEST(global_fifo_first_release_to_head_even_if_later_waiter_scores_better) {
  Harness h;
  const TimePoint t0 = t_at(kT0);
  CallLog log;                    // log + ids BEFORE the fill leases: scope
  TicketId t_head = 0, t_later = 0;  // exit destroys leases FIRST (their release
  auto all = fill_all(h, t0);     // must not fire callbacks into dead locals)
  h.acquire(h.req("W-head", t0), indefinite(), &t_head, &log);
  h.acquire(h.req("W-later", t0), indefinite(), &t_later, &log);
  CHECK_EQ(h.router_->queued_total(), 2);

  h.router_->release(h.id("jaguar"), t_at(kT0 + 100));  // one jaguar slot
  CHECK_EQ(log.count(), size_t{1});
  CHECK_EQ(log.at(0)->ticket, t_head);  // head wins the release…
  CHECK_TRUE(log.at(0)->admitted);
  // …even though scores are request-independent (identical for both), FIFO is
  // the decider: the LATER waiter must still wait.
  CHECK_EQ(h.router_->queued_total(), 1);
  h.router_->begin_shutdown();  // drain W-later before locals die
}

TEST(queue_timeout_at_exact_fake_time_via_expire_ticket) {
  Harness h;
  const TimePoint t0 = t_at(kT0);
  auto all = fill_all(h, t0);
  const Duration timeout(5000);
  CallLog log;
  TicketId t1 = 0;
  h.acquire(h.req("S", t0), timeout, &t1, &log);
  h.sink_.clear();

  // Nothing fires by itself: at the fake deadline the ticket is STILL queued
  // (only expire_ticket — driven by the wrapper/timer — resolves it).
  h.router_->snapshot(t_at(kT0 + 5000));
  CHECK_EQ(log.count(), size_t{0});
  CHECK_EQ(h.router_->queued_total(), 1);

  h.router_->expire_ticket(t1);  // the seam, driven at the fake deadline
  CHECK_EQ(log.count(), size_t{1});
  CHECK_FALSE(log.at(0)->admitted);
  CHECK_EQ(static_cast<int>(log.at(0)->why), static_cast<int>(Reject::QueueTimeout));
  CHECK_EQ(h.router_->queued_total(), 0);

  // Events: EvQueueTimeout fired BEFORE the AdmitFn, carrying the backend/
  // waited facts, then EvQueue leave to depth 0 (core.md §2). Observed from
  // inside done(): both events are already in the sink when the callback
  // runs ⇒ the emit ordering (timeout → leave → AdmitFn) is pinned.
  const auto* qt = h.sink_.last<status::EvQueueTimeout>();
  REQUIRE(qt != nullptr);
  CHECK(qt->backend.empty());  // global queue ⇒ ""
  CHECK_EQ(qt->waited.count(), timeout.count());
  const auto* eq = h.sink_.last<status::EvQueue>();
  REQUIRE(eq != nullptr);
  CHECK_EQ(eq->depth, 0);  // leave event
  CHECK_TRUE(h.sink_.count<status::EvQueue>() == 1);   // the leave…
  CHECK_TRUE(h.sink_.count<status::EvQueueTimeout>() == 1);
}

TEST(indefinite_ticket_ends_only_via_cancel_shutdown) {
  Harness h;
  const TimePoint t0 = t_at(kT0);
  auto all = fill_all(h, t0);
  CallLog log;
  TicketId t1 = 0;
  h.acquire(h.req("S", t0), indefinite(), &t1, &log);
  // Time passes — nothing expires on its own (§7.2 "--queue-timeout inf").
  for (int i = 1; i <= 10; ++i) h.router_->snapshot(t_at(kT0 + i * 10000));
  CHECK_EQ(log.count(), size_t{0});
  h.router_->cancel_ticket(t1, Reject::Shutdown);
  CHECK_EQ(log.count(), size_t{1});
  CHECK_EQ(static_cast<int>(log.at(0)->why), static_cast<int>(Reject::Shutdown));
}

TEST(head_of_queue_ticket_blocks_barging) {
  Harness h;
  const TimePoint t0 = t_at(kT0);
  auto all = fill_all(h, t0);
  CallLog log;
  TicketId t1 = 0;
  h.acquire(h.req("head", t0), indefinite(), &t1, &log);
  // A fresh arrival CANNOT barge: capacity exists for nobody (all full), so
  // it lands behind the head — and when capacity frees, the HEAD takes it.
  TicketId t2 = 0;
  h.acquire(h.req("next", t0), indefinite(), &t2, &log);
  CHECK_EQ(h.router_->queued_total(), 2);
  h.router_->release(h.id("taddy-1"), t_at(kT0 + 50));
  CHECK_EQ(log.count(), size_t{1});
  CHECK_EQ(log.at(0)->ticket, t1);  // head first; "next" must NOT barge
  h.router_->release(h.id("taddy-2"), t_at(kT0 + 60));
  CHECK_EQ(log.count(), size_t{2});
  CHECK_EQ(log.at(1)->ticket, t2);
}

TEST(bound_owns_its_backend_releases_over_the_global_head) {
  Harness h;  // Wait
  const TimePoint t0 = t_at(kT0);
  CallLog log;               // locals that callbacks write to: declared FIRST
  TicketId g = 0, bq = 0;
  auto all = fill_all(h, t0);  // all four slots busy
  const BackendId t1 = h.id("taddy-1");
  // GLOBAL head-of-queue waiter arrives FIRST…
  h.acquire(h.req("G", t0), indefinite(), &g, &log);
  // …a BOUND waiter to taddy-1 arrives LATER (lower FIFO precedence).
  const auto d = digest_of(chat_body("bound-to-t1"));
  h.bind("B", d, t1, t0);
  h.acquire(h.req("B", t0, &d), indefinite(), &bq, &log);
  CHECK_EQ(h.router_->queued_for(t1), 1);

  // taddy-1 frees: the BOUND waiter owns that backend's release (§7.2) — the
  // global head does NOT get it.
  h.router_->release(t1, t_at(kT0 + 100));
  CHECK_EQ(log.count(), size_t{1});
  CHECK_EQ(log.at(0)->ticket, bq);
  CHECK_EQ(log.at(0)->backend, t1);
  CHECK_EQ(h.router_->queued_total(), 1);   // global head still waiting
  CHECK_EQ(h.active("taddy-1"), 1);
}

TEST(spill_with_no_candidate_lands_in_global_fifo_and_admits_on_any_release) {
  Harness h(util::BoundFullPolicy::Spill);
  const TimePoint t0 = t_at(kT0);
  auto all = fill_all(h, t0);
  const auto d = digest_of(chat_body("spiller"));
  h.bind("SP", d, h.id("taddy-2"), t0);
  CallLog log;
  TicketId t1 = 0;
  auto r = h.acquire(h.req("SP", t0, &d), indefinite(), &t1, &log);
  REQUIRE(std::holds_alternative<TicketId>(r));  // NOT Reject (§7.2)
  CHECK_EQ(h.router_->queued_for(h.id("taddy-2")), 0);  // not the bound queue
  CHECK_EQ(h.router_->queued_total(), 1);               // GLOBAL FIFO

  // Admitted on the next release of ANY backend (unbound re-scoring).
  h.router_->release(h.id("jaguar"), t_at(kT0 + 100));
  CHECK_EQ(log.count(), size_t{1});
  CHECK_TRUE(log.at(0)->admitted);
  CHECK_EQ(log.at(0)->backend, h.id("jaguar"));
}

TEST(warm_refresh_on_release_window_penalizes_other_sessions) {
  Harness h;
  const TimePoint t0 = t_at(kT0);
  // Drive S onto taddy-1 and hold; then "advance the fake clock" and let the
  // Lease dtor release (last_now_ seam, router.hpp NOTE(M3)).
  std::vector<BackendId> only_t1{h.id("jaguar"), h.id("taddy-2")};
  auto v = h.router_->try_acquire(h.req("S", t0, nullptr, only_t1), indefinite(),
                                  {});
  std::optional<Lease> s_lease = std::move(std::get<Lease>(v));
  CHECK_EQ(h.active("taddy-1"), 1);
  CHECK_EQ(h.warm("taddy-1"), std::string("S"));
  CHECK_EQ(h.warm_since("taddy-1"), t0);

  const TimePoint t_release = t_at(kT0 + 4000);
  h.advance(t_release);                    // advance the injected clock
  s_lease.reset();                         // Lease dtor → release at that time
  CHECK_EQ(h.active("taddy-1"), 0);
  CHECK_EQ(h.warm_since("taddy-1"), t_release);  // cache-complete refresh
  CHECK_EQ(h.warm("taddy-1"), std::string("S"));  // holder kept (window owner)

  // A DIFFERENT session scoring taddy-1 inside warm_since+cache_reserve (600 s
  // default → t_release + 599 s is inside) must take the ×0.25 penalty.
  StaticWeightPolicy pol(*h.aff_, h.opts_);
  const auto other_req = h.req("OTHER", t_release + std::chrono::seconds(599));
  const double penalized = pol.score(*h.backend("taddy-1"), other_req);
  CHECK_TRUE(penalized < 1.0 - 1e-9 && penalized > 0.2);  // == 0.25 speed*pen
  // …and the SAME session does NOT:
  const auto same_req = h.req("S", t_release + std::chrono::seconds(599));
  CHECK_EQ(pol.score(*h.backend("taddy-1"), same_req), 1.0);
  // …outside the window, no penalty either:
  const auto late_req = h.req("OTHER", t_release + std::chrono::seconds(601));
  CHECK_EQ(pol.score(*h.backend("taddy-1"), late_req), 1.0);
}

TEST(excluded_backend_never_chosen_even_as_only_candidate) {
  Harness h;
  const TimePoint t0 = t_at(kT0);
  // Occupy the taddies ONLY (jaguar keeps BOTH slots free): the request
  // blacklists ALL THREE backends, so its candidate set is empty while a
  // healthy excluded backend has capacity. It must QUEUE (global FIFO — my
  // NOTE(M3) reading: §7.2 "Unbound, no candidates: single global FIFO";
  // at-enqueue NoHealthyBackend is reserved for zero healthy backends §7.4),
  // and the excluded jaguar slot must stay untouched.
  std::vector<std::optional<Lease>> taddy_leases;
  std::vector<BackendId> no_jaguar{h.id("jaguar")};
  for (int i = 0; i < 2; ++i) {
    auto v = h.router_->try_acquire(h.req("taddy-occupancy", t0, nullptr, no_jaguar),
                                    indefinite(), {});
    taddy_leases.push_back(std::move(std::get<Lease>(v)));
  }
  CHECK_EQ(h.active("jaguar"), 0);
  CHECK_EQ(h.active("taddy-1"), 1);
  CHECK_EQ(h.active("taddy-2"), 1);
  CallLog log;
  TicketId t1 = 0;
  std::vector<BackendId> excl{h.id("jaguar"), h.id("taddy-1"), h.id("taddy-2")};
  auto r = h.acquire(h.req("R", t0, nullptr, excl), indefinite(), &t1, &log);
  REQUIRE(std::holds_alternative<TicketId>(r));  // queued, NOT chosen
  CHECK_EQ(h.active("jaguar"), 0);               // excluded slot untouched
  CHECK_EQ(log.count(), size_t{0});
  h.router_->release(h.id("jaguar"), t_at(kT0 + 50));  // no-op: jaguar idle
  CHECK_EQ(h.router_->queued_total(), 1);              // no wake admission
  h.router_->cancel_ticket(t1, Reject::Shutdown);
  // Free of the jaguar exclusion, the same session lands on jaguar — the
  // excluded-everything wait was the blacklist, not capacity.
  auto r2 = h.router_->try_acquire(
      h.req("R", t0, nullptr, {h.id("taddy-1"), h.id("taddy-2")}), indefinite(), {});
  auto* l2 = std::get_if<Lease>(&r2);
  REQUIRE(l2 != nullptr);
  CHECK_EQ(l2->backend(), h.id("jaguar"));
}

TEST(wake_with_exclude_redecides_to_second_best) {
  Harness h;
  const TimePoint t0 = t_at(kT0);
  auto all = fill_all(h, t0);  // everything busy
  // Head waiter blacklists taddy-1 (its natural best when free? all score
  // per §7.1 — taddy-1 would tie as second-best behind jaguar; with jaguar
  // full and taddy-1 excluded, on release it must take taddy-2).
  CallLog log;
  TicketId t1 = 0;
  h.acquire(h.req("X", t0, nullptr, {h.id("taddy-1")}), indefinite(), &t1, &log);
  h.router_->release(h.id("taddy-2"), t_at(kT0 + 100));
  CHECK_EQ(log.count(), size_t{1});
  CHECK_EQ(log.at(0)->backend, h.id("taddy-2"));  // re-decided around exclude
}

TEST_MAIN()

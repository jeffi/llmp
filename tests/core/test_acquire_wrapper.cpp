// core.md §3 test_acquire_wrapper — THREADED-only blocking acquire() semantics
// (router_wait.cpp, L8 ticket-local wait). These run on the WALL clock on
// purpose: the shared fake-clock suite already owns "exact time" assertions,
// so timing here is bounded with llmp::test::latency slack only (00-infra §4,
// testkit §4). Real std::thread is used to land a release between slices.
#include "core_test.hpp"

#include <llmp/core/router.hpp>
#include <llmp/util/time.hpp>

#include <chrono>
#include <optional>
#include <string>
#include <thread>
#include <variant>

using namespace coretest;
using llmp::core::Lease;
using llmp::core::Reject;
using llmp::core::TicketId;
namespace util = llmp::util;

namespace {

// Occupy b's only free slot with a held lease (excludes every other backend
// so placement is forced).
Lease occupy(Harness& h, std::string_view victim, const char* session,
             TimePoint now) {
  std::vector<llmp::core::BackendId> excl;
  for (llmp::core::Backend* b : h.reg_->all())
    if (b->cfg.name != victim) excl.push_back(b->id);
  auto v = h.router_->try_acquire(h.req(session, now, nullptr, excl),
                                  util::indefinite(), {});
  std::optional<Lease> l{std::move(std::get<Lease>(v))};
  CHECK(l->backend() == h.id(victim));
  return std::move(*l);
}

}  // namespace

TEST(wrapper_passes_through_immediate_lease) {
  Harness h;
  const TimePoint now = util::now();
  h.healthy(now);
  const auto r = h.router_->acquire(h.req("S", now), util::indefinite(),
                                    [] { return false; });
  const Lease* l = std::get_if<Lease>(&r);
  REQUIRE_MSG(l != nullptr, "healthy backends → immediate Lease");
  CHECK_EQ(h.active("jaguar"), 1);  // §7.1 default pick
  CHECK_EQ(h.router_->queued_total(), 0);
}

TEST(wrapper_at_enqueue_reject_passes_through) {
  Harness h;
  h.healthy(util::now());
  h.router_->begin_shutdown();
  const auto r = h.router_->acquire(h.req("S", util::now()), util::indefinite(),
                                    [] { return false; });
  const Reject* j = std::get_if<Reject>(&r);
  REQUIRE(j != nullptr);
  CHECK_EQ(static_cast<int>(*j), static_cast<int>(Reject::Shutdown));
}

TEST(wrapper_deadline_surfaces_queue_timeout) {
  Harness h;
  const TimePoint now = util::now();
  h.healthy(now);
  std::optional<Lease> held{occupy(h, "taddy-1", "H", now)};  // only slot gone
  // Bind S to taddy-1 → bound Wait ticket on a full backend.
  const auto d = digest_of(chat_body("deadline"));
  h.bind("S", d, h.id("taddy-1"), now);
  const auto started = std::chrono::steady_clock::now();
  const auto r = h.router_->acquire(h.req("S", now, &d),
                                    std::chrono::milliseconds(100),
                                    [] { return false; });
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  const Reject* j = std::get_if<Reject>(&r);
  REQUIRE(j != nullptr);
  CHECK_EQ(static_cast<int>(*j), static_cast<int>(Reject::QueueTimeout));
  CHECK(elapsed >= std::chrono::milliseconds(50));  // it really waited
  CHECK(elapsed <= llmp::test::latency(1000));      // and really woke up
  CHECK_EQ(h.router_->queued_total(), 0);           // ticket fully retired
}

TEST(wrapper_cancel_true_cancels_ticket_with_shutdown) {
  Harness h;
  const TimePoint now = util::now();
  h.healthy(now);
  std::optional<Lease> held{occupy(h, "taddy-1", "H", now)};
  const auto d = digest_of(chat_body("hangup"));
  h.bind("S", d, h.id("taddy-1"), now);
  const auto started = std::chrono::steady_clock::now();
  // Cancel flips ~100 ms in; the wrapper evaluates it per ≤250 ms slice.
  const auto r = h.router_->acquire(h.req("S", now, &d), util::indefinite(),
                                    [started] {
                                      return std::chrono::steady_clock::now() -
                                                 started >=
                                             std::chrono::milliseconds(100);
                                    });
  const Reject* j = std::get_if<Reject>(&r);
  REQUIRE(j != nullptr);
  CHECK_EQ(static_cast<int>(*j), static_cast<int>(Reject::Shutdown));
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  CHECK(elapsed <= llmp::test::latency(1000));  // cancel_ticket fired promptly
  CHECK_EQ(h.router_->queued_total(), 0);
}

TEST(wrapper_release_between_slices_wakes_without_loss) {
  Harness h;
  const TimePoint now = util::now();
  h.healthy(now);
  Lease held = occupy(h, "taddy-1", "H", now);
  const auto d = digest_of(chat_body("wake me"));
  h.bind("S", d, h.id("taddy-1"), now);
  // Release lands at ~100 ms — inside the FIRST 250 ms slice, i.e. while the
  // wrapper is in cv.wait_for: only a correct L8 notify path can surface it
  // (a lost wakeup would strand the wait until its deadline).
  std::thread releaser([l = std::optional<Lease>{std::move(held)}]() mutable {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    l.reset();  // ~Lease → release → admission pass → L8 notify
  });
  const auto r = h.router_->acquire(h.req("S", now, &d),
                                    std::chrono::seconds(5), [] { return false; });
  releaser.join();
  const Lease* l = std::get_if<Lease>(&r);
  REQUIRE_MSG(l != nullptr, "release must admit the bound waiter");
  CHECK_EQ(l->backend(), h.id("taddy-1"));  // bound waiter owns its release
  CHECK_EQ(h.router_->queued_total(), 0);
  CHECK_EQ(h.router_->queued_for(h.id("taddy-1")), 0);
}

TEST(wrapper_outcome_equals_the_admitfn_outcome) {
  // The wrapper resolves through its OWN AdmitFn (the ticket-local slot); its
  // return value must be exactly what that callback received. Drive both
  // paths for the same scenario: wrapper (slot) vs direct try_acquire (done).
  Harness h;
  const TimePoint now = util::now();
  h.healthy(now);
  std::optional<Lease> held{occupy(h, "taddy-1", "H", now)};
  const auto d = digest_of(chat_body("equal outcome"));
  h.bind("S", d, h.id("taddy-1"), now);

  std::optional<Lease> direct;
  auto v = h.router_->try_acquire(
      h.req("S", now, &d), util::indefinite(),
      [&direct](std::variant<Lease, Reject> out) {
        if (Lease* l = std::get_if<Lease>(&out)) direct.emplace(std::move(*l));
      });
  REQUIRE(std::holds_alternative<TicketId>(v));
  held.reset();  // release → the waiter's done fires with the freed slot
  REQUIRE(direct.has_value());
  const BackendId via_admitfn = direct->backend();
  direct.reset();

  // Same scenario through the wrapper: queue on the occupied backend, have a
  // foreign thread release mid-wait, and the wrapper returns exactly what its
  // own AdmitFn received (the L8 slot is filled by that callback).
  Lease held2 = occupy(h, "taddy-1", "H2", now);
  std::thread releaser([l = std::optional<Lease>{std::move(held2)}]() mutable {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    l.reset();
  });
  const auto r = h.router_->acquire(h.req("S", now, &d), std::chrono::seconds(5),
                                    [] { return false; });
  releaser.join();
  const Lease* l = std::get_if<Lease>(&r);
  REQUIRE_MSG(l != nullptr, "wrapper must resolve via its AdmitFn slot");
  CHECK_EQ(l->backend(), via_admitfn);  // identical to the AdmitFn channel
  CHECK_EQ(h.router_->queued_total(), 0);
}

TEST_MAIN()

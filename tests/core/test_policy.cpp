// core.md §3 test_policy — scoring table over every llmp-spec §7.1 case:
// base formula, warm penalty on/off, cache_reserve == 0, active degradation,
// unhealthy filter, slot-full filter, exclude filter, and the full tie-break
// chain (fewer active → least last_used → lexicographic name). score() is
// pure, so the filter cases build bare Backend structs; the tie-break chain
// is pinned through the REAL selection path (try_acquire's choice).
#include "core_test.hpp"

#include <llmp/core/policy.hpp>
#include <llmp/util/options.hpp>

#include <string>

using namespace coretest;
using llmp::core::AffinityIndex;
using llmp::core::Backend;
using llmp::core::HealthState;
using llmp::core::Lease;
using llmp::core::RouteRequest;
using llmp::core::StaticWeightPolicy;
namespace util = llmp::util;

namespace {

// A bare backend for direct score() calls (no registry/router involved).
Backend bare(unsigned id, std::string name, double speed, int slots,
             HealthState hs = HealthState::Healthy) {
  Backend b;
  b.id = id;
  b.cfg = util::BackendOpt{std::move(name), "127.0.0.1", 18000, slots, speed, "", ""};
  b.health = hs;
  return b;
}

struct PolicyFixture {
  AffinityIndex idx{AffinityIndex::Config{std::chrono::hours(1), 64}};
  util::Options opts;  // §7.1 defaults: warm_penalty 0.25, reserve 600 s, on
  StaticWeightPolicy pol{idx, opts};
};

RouteRequest req_of(std::string session, TimePoint now) {
  return RouteRequest{llmp::core::SessionKey{std::move(session)}, nullptr, "m",
                      now, {}};
}

}  // namespace

// ------------------------------------------------------------ filters ------
TEST(unhealthy_and_unknown_are_never_candidates) {
  PolicyFixture f;
  const auto r = req_of("S", t_at(0));
  CHECK_EQ(f.pol.score(bare(1, "u", 2.0, 2, HealthState::Unhealthy), r), -1.0);
  CHECK_EQ(f.pol.score(bare(2, "k", 2.0, 2, HealthState::Unknown), r), -1.0);
}

TEST(slot_full_backend_is_not_a_candidate) {
  PolicyFixture f;
  auto b = bare(1, "full", 2.0, 2);
  b.active = 2;
  CHECK_EQ(f.pol.score(b, req_of("S", t_at(0))), -1.0);
  b.active = 1;  // one slot free again → candidate
  CHECK_EQ(f.pol.score(b, req_of("S", t_at(0))), 1.0);
}

TEST(excluded_backend_never_a_candidate) {
  PolicyFixture f;
  auto r = req_of("S", t_at(0));
  r.exclude = {1U};
  CHECK_EQ(f.pol.score(bare(1, "blacklisted", 2.0, 2), r), -1.0);
  CHECK_EQ(f.pol.score(bare(2, "innocent", 2.0, 2), r), 2.0);  // untouched
}

// -------------------------------------------------------------- formula ----
TEST(base_score_is_speed_over_active_plus_one) {
  PolicyFixture f;
  auto b = bare(1, "jaguar", 2.0, 2);
  const auto r = req_of("S", t_at(0));
  CHECK_EQ(f.pol.score(b, r), 2.0);
  b.active = 1;
  CHECK_EQ(f.pol.score(b, r), 1.0);
  auto wide = bare(2, "np4", 2.0, 4);  // below slot-full: degradation, not filter
  wide.active = 3;
  CHECK_EQ(f.pol.score(wide, r), 0.5);
}

// ---------------------------------------------------------- warm penalty ---
TEST(warm_for_other_session_within_reserve_is_penalized) {
  PolicyFixture f;  // penalty 0.25, cache_reserve 600 s (defaults)
  auto b = bare(1, "jaguar", 2.0, 2);
  b.warm_holder = std::string("OTHER");
  b.warm_since = t_at(1000);
  CHECK_EQ(f.pol.score(b, req_of("S", t_at(1000))), 0.5);  // 2.0 × 0.25
  // Exactly at the window edge the penalty is still in force (<=):
  CHECK_EQ(f.pol.score(b, req_of("S", t_at(1000) + std::chrono::seconds(600))),
           0.5);
  // One tick past the window: cold again for everyone else.
  CHECK_EQ(f.pol.score(b, req_of("S", t_at(1000) + std::chrono::seconds(601))),
           2.0);
}

TEST(warm_for_this_session_is_never_penalized) {
  PolicyFixture f;
  auto b = bare(1, "taddy", 1.0, 1);
  b.warm_holder = std::string("S");
  b.warm_since = t_at(0);
  CHECK_EQ(f.pol.score(b, req_of("S", t_at(10))), 1.0);
}

TEST(warm_penalty_flag_off_and_reserve_zero_disable_penalty) {
  PolicyFixture f;
  auto b = bare(1, "jaguar", 2.0, 2);
  b.warm_holder = std::string("OTHER");
  b.warm_since = t_at(0);
  f.opts.warm_penalty_enabled = false;
  CHECK_EQ(f.pol.score(b, req_of("S", t_at(1))), 2.0);
  f.opts.warm_penalty_enabled = true;
  f.opts.cache_reserve = std::chrono::milliseconds(0);  // §2: 0 disables
  CHECK_EQ(f.pol.score(b, req_of("S", t_at(1))), 2.0);
}

TEST(active_degradation_and_penalty_compose) {
  PolicyFixture f;
  auto b = bare(1, "jaguar", 2.0, 2);
  b.active = 1;                    // 2.0/2 = 1.0
  b.warm_holder = std::string("X");  // × 0.25
  b.warm_since = t_at(0);
  CHECK_EQ(f.pol.score(b, req_of("S", t_at(1))), 0.25);
}

// --------------------------------------------------- tie-break via router --
// The chain lives in the selection path (Router::best_locked), so pin it by
// routing unbound requests (digest nullptr) on the real §7.1 harness.
TEST(tiebreak_fewer_active_beats_equal_score) {
  Harness h;  // jaguar 2.0/2, taddies 1.0/1 — all healthy at t0
  const TimePoint t = t_at(100);
  // Occupy one jaguar slot → jaguar 2.0/2 = 1.0 == every idle taddy (1.0).
  std::vector<BackendId> no_taddies{h.id("taddy-1"), h.id("taddy-2")};
  auto v = h.router_->try_acquire(h.req("H", t, nullptr, no_taddies),
                                  util::indefinite(), {});
  std::optional<Lease> held = std::move(std::get<Lease>(v));
  CHECK_EQ(held->backend(), h.id("jaguar"));
  // New request: three-way score tie at 1.0 → fewest active wins → a taddy;
  // both taddies fresh (equal last_used) → lexicographic → taddy-1.
  auto v2 = h.router_->try_acquire(h.req("N", t), util::indefinite(), {});
  std::optional<Lease> l2 = std::move(std::get<Lease>(v2));
  CHECK_EQ(l2->backend(), h.id("taddy-1"));
}

TEST(tiebreak_least_recently_used_wins) {
  Harness h;
  // Make the taddies score-equal and equally idle, then age taddy-1's use.
  h.backend("jaguar")->active = 2;  // jaguar full: taddies only candidates
  h.backend("taddy-1")->last_used = t_at(50);
  h.backend("taddy-2")->last_used = t_at(30);  // least recently used
  auto v = h.router_->try_acquire(h.req("S", t_at(60)), util::indefinite(), {});
  std::optional<Lease> l = std::move(std::get<Lease>(v));
  CHECK_EQ(l->backend(), h.id("taddy-2"));
}

TEST(tiebreak_lexicographic_name_wins_when_all_else_equal) {
  Harness h;
  h.backend("jaguar")->active = 2;  // force the taddy tie
  // Both taddies: never used (equal last_used), equal active, equal score.
  auto v = h.router_->try_acquire(h.req("S", t_at(10)), util::indefinite(), {});
  std::optional<Lease> l = std::move(std::get<Lease>(v));
  CHECK_EQ(l->backend(), h.id("taddy-1"));  // lexicographic (§7.1)
}

TEST_MAIN()

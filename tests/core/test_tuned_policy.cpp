// core.md §3 test_tuned_policy — M6c speed tier (self-tuning.md §5,
// decision #35): TunedPolicy swaps ONLY the §7.1 prior (static_hint) — hot
// measured tps@1 replaces the cfg.speed hint; every other part of the
// formula (candidate filters, active degradation, warm penalty) must match
// StaticWeightPolicy exactly, and the COLD path must be the exact v0.1.1
// math. Core stays dependency-free, so the source here is a fake; the
// PerfModel adapter itself is exercised by tests/integration/test_tune_placement.
#include "core_test.hpp"

#include <llmp/core/policy.hpp>
#include <llmp/util/options.hpp>

#include <map>
#include <string>

using namespace coretest;
using llmp::core::AffinityIndex;
using llmp::core::Backend;
using llmp::core::HealthState;
using llmp::core::MeasuredSpeedSource;
using llmp::core::RouteRequest;
using llmp::core::StaticWeightPolicy;
using llmp::core::TunedPolicy;
namespace util = llmp::util;

namespace {

Backend bare(unsigned id, std::string name, double speed, int slots,
             HealthState hs = HealthState::Healthy) {
  Backend b;
  b.id = id;
  b.cfg = util::BackendOpt{std::move(name), "127.0.0.1", 18000, slots, speed, "", ""};
  b.health = hs;
  return b;
}

// Fake oracle: hot values by name; `ret` toggles the whole source off and
// `bogus` tests the nonpositive-value guard (a measured tps of 0 must never
// masquerade as a real estimate).
struct FakeSpeed final : MeasuredSpeedSource {
  std::map<std::string, double> vals;
  bool ret = true;
  bool bogus = false;
  mutable int calls = 0;  // read-side probe counter (const method)
  bool measured_tps(std::string_view name, double& out) const override {
    ++calls;
    if (!ret) return false;
    auto it = vals.find(std::string(name));
    if (it == vals.end()) return false;
    out = bogus ? 0.0 : it->second;
    return true;
  }
};

struct Fixture {
  AffinityIndex idx{AffinityIndex::Config{std::chrono::hours(1), 64}};
  util::Options opts;  // §7.1 defaults, same as test_policy
  StaticWeightPolicy base{idx, opts};
};

RouteRequest req_of(std::string session, TimePoint now) {
  return RouteRequest{llmp::core::SessionKey{std::move(session)}, nullptr, "m",
                      now, {}};
}

}  // namespace

TEST(cold_source_is_the_exact_v0_1_1_formula) {
  Fixture f;
  TunedPolicy pol{f.idx, f.opts, nullptr};  // no source at all
  FakeSpeed cold;                            // source wired, everything cold
  TunedPolicy pol_cold{f.idx, f.opts, &cold};
  const auto r = req_of("S", t_at(0));
  const Backend cands[] = {bare(1, "a", 100.0, 2), bare(2, "b", 10.0, 2),
                           bare(3, "c", 1.0, 1, HealthState::Unknown),
                           bare(4, "d", 50.0, 2, HealthState::Unhealthy)};
  for (const Backend& b : cands) {
    CHECK_EQ(pol.score(b, r), f.base.score(b, r));      // -1.0 filters too
    CHECK_EQ(pol_cold.score(b, r), f.base.score(b, r));
  }
  // Active degradation and the warm penalty ride the IDENTICAL path:
  Backend busy = bare(1, "a", 100.0, 4);
  busy.active = 2;
  CHECK_EQ(pol_cold.score(busy, r), 100.0 / 3.0);
  busy.warm_holder = std::string("OTHER");
  busy.warm_since = t_at(0);
  CHECK_EQ(pol_cold.score(busy, r), 100.0 / 3.0 * 0.25);
  CHECK_EQ(pol.score(busy, r), f.base.score(busy, r));
}

TEST(hot_measurement_replaces_the_hint_exactly) {
  Fixture f;
  FakeSpeed src;
  src.vals["a"] = 4.0;  // the hint said 100 — the box says 4
  TunedPolicy pol{f.idx, f.opts, &src};
  const auto r = req_of("S", t_at(0));
  // §7.1 shape on the MEASURED value: 4 / (0+1); hint never leaks in:
  CHECK_EQ(pol.score(bare(1, "a", 100.0, 2), r), 4.0);
  Backend busy = bare(1, "a", 100.0, 4);
  busy.active = 3;
  CHECK_EQ(pol.score(busy, r), 4.0 / 4.0);
  // Warm penalty multiplies the measured value (formula SHAPE unchanged):
  busy.warm_holder = std::string("OTHER");
  busy.warm_since = t_at(0);
  CHECK_EQ(pol.score(busy, r), 4.0 / 4.0 * 0.25);
  // Cold names keep their hint (fallback is per-backend):
  CHECK_EQ(pol.score(bare(2, "b", 10.0, 2), r), 10.0);
  // Filters unchanged with a hot source: full/unhealthy ⇒ -1.0 regardless.
  Backend full = bare(1, "a", 100.0, 2);
  full.active = 2;
  CHECK_EQ(pol.score(full, r), -1.0);
  CHECK_EQ(pol.score(bare(1, "a", 100.0, 2, HealthState::Unhealthy), r), -1.0);
}

TEST(invalid_measurements_fall_back_to_the_hint) {
  Fixture f;
  const auto r = req_of("S", t_at(0));
  FakeSpeed zero_val;
  zero_val.vals["a"] = 4.0;
  zero_val.bogus = true;  // claims hot but reports 0.0
  TunedPolicy pol_zero{f.idx, f.opts, &zero_val};
  CHECK_EQ(pol_zero.score(bare(1, "a", 100.0, 2), r), 100.0);
  FakeSpeed off;
  off.vals["a"] = 4.0;
  off.ret = false;  // cold gate: source declines
  TunedPolicy pol_off{f.idx, f.opts, &off};
  CHECK_EQ(pol_off.score(bare(1, "a", 100.0, 2), r), 100.0);
}

TEST(source_is_consulted_once_per_score_only_for_candidates) {
  Fixture f;
  FakeSpeed src;
  src.vals["a"] = 4.0;
  TunedPolicy pol{f.idx, f.opts, &src};
  // Non-candidate: score() returns -1.0 BEFORE consulting the oracle — the
  // hot read must not buy cost on filtered backends (score runs under L3).
  Backend full = bare(1, "a", 100.0, 1);
  full.active = 1;
  CHECK_EQ(pol.score(full, req_of("S", t_at(0))), -1.0);
  CHECK_EQ(src.calls, 0);
  RouteRequest r = req_of("S", t_at(0));
  r.exclude = {1U};
  CHECK_EQ(pol.score(bare(1, "a", 100.0, 2), r), -1.0);
  CHECK_EQ(src.calls, 0);
  CHECK_EQ(pol.score(bare(1, "a", 100.0, 2), req_of("S", t_at(0))), 4.0);
  CHECK_EQ(src.calls, 1);
}

TEST_MAIN()

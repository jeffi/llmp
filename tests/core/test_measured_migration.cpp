// core.md §3 test_measured_migration — the bound-session veto end-to-end
// through the REAL Router kernel on a fake clock (llmp-spec §7.1 migration
// note, decision #39). The seam lives in the bound direct-admit branch: the
// policy may re-point an admit that affinity would have kept, but only after
// the margin held THROUGHOUT the dwell and the cooldown has passed — and the
// re-validated pick must survive §7.1's filters. Everything here asserts
// which backend the LEASE lands on; lower-tier behavior (default
// migration_target = keep) is owned by every existing router test staying
// green, pinned once more by the static-policy case below.
#include "core_test.hpp"

#include <llmp/core/policy.hpp>
#include <llmp/util/options.hpp>

#include <map>
#include <string>

using namespace coretest;
using llmp::core::AffinityIndex;
using llmp::core::Backend;
using llmp::core::BackendId;
using llmp::core::BackendRegistry;
using llmp::core::MeasuredPolicy;
using llmp::core::MigrationConfig;
using llmp::core::PlacementOracle;
using llmp::core::PromptDigest;
using llmp::core::RateEst;
using llmp::core::RouteRequest;
using llmp::core::Router;
using llmp::core::StaticWeightPolicy;
namespace util = llmp::util;

namespace {

// name → trusted posterior level (absent ⇒ no answer: cold prior stands).
// Only the level matters here; σ stays 0 so the veto compares raw rates and
// the arithmetic in the timelines below is exact.
struct FakeOracle final : PlacementOracle {
  std::map<std::string, double> rate;  // trusted posterior level
  bool tps_at(std::string_view, int, double&) const override { return false; }
  bool prefill_tps(std::string_view, double&) const override { return false; }
  bool gen_tokens(double&) const override { return false; }
  bool rate_estimate(std::string_view n, int, RateEst& out) const override {
    auto it = rate.find(std::string(n));
    if (it == rate.end() || it->second <= 0.0) return false;
    out.tps = it->second;
    return true;
  }
};

// Harness-shaped fixture on MeasuredPolicy: jaguar (2.0, 2 slots),
// taddy-1/taddy-2 (1.0, 1 slot). opts_.migrate_margin mirrors cfg.margin the
// way main.cpp wires both from the same CLI values.
class MigFixture {
 public:
  explicit MigFixture(MigrationConfig cfg) : cfg_(cfg) {
    opts_.backends = {
        {"jaguar", "127.0.0.1", 18001, 2, 2.0, "", ""},
        {"taddy-1", "127.0.0.1", 18002, 1, 1.0, "", ""},
        {"taddy-2", "127.0.0.1", 18003, 1, 1.0, "", ""},
    };
    opts_.migrate_margin = cfg.margin;
    reg_.emplace(opts_);
    aff_.emplace(AffinityIndex::Config{opts_.session_ttl, opts_.max_bindings});
    pol_.emplace(*aff_, opts_, &orc_, cfg_);
    router_.emplace(*reg_, *aff_, *pol_, opts_, &sink_, nullptr);
    for (Backend* b : reg_->all())
      router_->on_health(b->id, true, "probe ok", t_at(0));
  }

  // Index S→b the way the pipeline does at admit (§4.3 step 6), then acquire
  // at `now`; returns the backend the LEASE landed on. Lease releases at the
  // end of each call — one in-flight request per timeline step.
  BackendId bound_acquire(const std::string& session, const PromptDigest& d,
                          BackendId b, TimePoint now) {
    aff_->index(session, d, b, now);
    RouteRequest r{llmp::core::SessionKey{session}, &d, "m", now, {}};
    auto res = router_->try_acquire(r, util::indefinite(),
                                    [](std::variant<Lease, Reject>) {});
    auto* l = std::get_if<Lease>(&res);
    REQUIRE(l != nullptr);  // bound + healthy + free ⇒ immediate Lease
    return l->backend();
  }

  BackendId id(std::string_view name) {
    Backend* b = reg_->by_name(name);
    REQUIRE(b != nullptr);
    return b->id;
  }

  MigrationConfig cfg_;
  FakeOracle orc_;
  Options opts_;
  RecSink sink_;
  std::optional<BackendRegistry> reg_;
  std::optional<AffinityIndex> aff_;
  std::optional<MeasuredPolicy> pol_;
  std::optional<Router> router_;
};

// Static-policy fixture: proves the DEFAULT migration_target keeps every
// binding verbatim even when an alternative is absurdly faster.
class StaticFixture {
 public:
  StaticFixture() {
    opts_.backends = {
        {"jaguar", "127.0.0.1", 18001, 2, 2.0, "", ""},
        {"taddy-1", "127.0.0.1", 18002, 1, 1.0, "", ""},
    };
    reg_.emplace(opts_);
    aff_.emplace(AffinityIndex::Config{opts_.session_ttl, opts_.max_bindings});
    pol_.emplace(*aff_, opts_);
    router_.emplace(*reg_, *aff_, *pol_, opts_, &sink_, nullptr);
    for (Backend* b : reg_->all())
      router_->on_health(b->id, true, "probe ok", t_at(0));
  }
  Options opts_;
  RecSink sink_;
  std::optional<BackendRegistry> reg_;
  std::optional<AffinityIndex> aff_;
  std::optional<StaticWeightPolicy> pol_;
  std::optional<Router> router_;
};

}  // namespace

TEST(dwell_then_move_and_binding_follows_the_admit) {
  // dwell 30 s, cooldown 100 s, margin 1.25 (ms values keep the clock exact).
  MigFixture f{MigrationConfig{1.25, util::Duration(30000),
                               util::Duration(100000)}};
  const BackendId jag = f.id("jaguar"), t1 = f.id("taddy-1");
  const json::Value v = chat_body("hello");
  const PromptDigest d = digest_of(v);

  // taddy-1 keeps its cold prior 1.0; jaguar's trusted posterior says 40 —
  // with no warm on jaguar yet, that is an order of magnitude over the
  // bound box. Session S is bound to taddy-1.
  f.orc_.rate["jaguar"] = 40.0;

  // t=0: first margin-meeting call only STARTS the dwell.
  CHECK_EQ(f.bound_acquire("S", d, t1, t_at(0)), t1);
  // t=29.999 s: margin sustained, dwell a hair short — affinity holds.
  CHECK_EQ(f.bound_acquire("S", d, t1, t_at(29999)), t1);
  // t=30 s: dwell elapsed, cooldown never armed — the veto fires, and the
  // ADMIT (not just the hint) moves: the binding re-indexed at the target
  // (pipeline behavior) means the NEXT request is bound to jaguar outright.
  CHECK_EQ(f.bound_acquire("S", d, t1, t_at(30000)), jag);
  CHECK_EQ(f.bound_acquire("S", d, jag, t_at(31000)), jag);
  CHECK_EQ(f.bound_acquire("S", d, jag, t_at(300000)), jag);  // keeps itself
}

TEST(cooldown_holds_a_dwell_completed_move) {
  MigFixture f{MigrationConfig{1.25, util::Duration(30000),
                               util::Duration(100000)}};
  const BackendId jag = f.id("jaguar"), t1 = f.id("taddy-1"),
                  t2 = f.id("taddy-2");
  const json::Value v = chat_body("hello");
  const PromptDigest d = digest_of(v);

  // Move #1 at t=46 s (dwell from 16).
  f.orc_.rate["jaguar"] = 40.0;
  CHECK_EQ(f.bound_acquire("S", d, t1, t_at(16000)), t1);   // dwell starts
  CHECK_EQ(f.bound_acquire("S", d, t1, t_at(46000)), jag);  // move #1
  f.bound_acquire("S", d, jag, t_at(46000));                // pipeline rebinds

  // The world flips: jaguar's posterior is gone (cold prior 2.0), taddy-2 is
  // the fast box (40 × 0.25 penalty = 10 ≥ 1.25·2.0). Dwell against taddy-2
  // would COMPLETE at t=77 s — but cooldown from move #1 runs to t=146 s.
  f.orc_.rate.erase("jaguar");
  f.orc_.rate["taddy-2"] = 40.0;
  CHECK_EQ(f.bound_acquire("S", d, jag, t_at(47000)), jag);   // dwell starts
  CHECK_EQ(f.bound_acquire("S", d, jag, t_at(100000)), jag);  // dwell done,
                                                              // cooldown: no
  // t=147 s: cooldown expired (101 s), dwell long since sustained → move.
  CHECK_EQ(f.bound_acquire("S", d, jag, t_at(147000)), t2);
}

TEST(margin_thresholds_and_disablers_keep_the_binding) {
  const json::Value v = chat_body("hello");
  const PromptDigest d = digest_of(v);

  {  // margin exactly 1.25 is the DOCUMENTED off switch at the Router seam:
    // the policy is never consulted, no matter how fast jaguar looks.
    MigFixture f{MigrationConfig{2.0, util::Duration(1000),
                                 util::Duration(0)}};
    f.opts_.migrate_margin = 1.0;  // the Router-side gate (main.cpp wires it)
    f.orc_.rate["jaguar"] = 1000.0;
    CHECK_EQ(f.bound_acquire("S", d, f.id("taddy-1"), t_at(0)),
             f.id("taddy-1"));
    CHECK_EQ(f.bound_acquire("S", d, f.id("taddy-1"), t_at(1000000)),
             f.id("taddy-1"));
  }
  {  // margin 1.0 INSIDE the policy (seam active — opts mirror bumped to
    // 2.0, the way a mistuned wiring could do): sustained 1000× advantage,
    // dwell long past — still bound.
    MigFixture f{MigrationConfig{1.0, util::Duration(1000),
                                 util::Duration(0)}};
    f.opts_.migrate_margin = 2.0;  // Router seam ON, policy veto OFF
    f.orc_.rate["jaguar"] = 1000.0;
    CHECK_EQ(f.bound_acquire("S", d, f.id("taddy-1"), t_at(0)),
             f.id("taddy-1"));
    CHECK_EQ(f.bound_acquire("S", d, f.id("taddy-1"), t_at(1000000)),
             f.id("taddy-1"));
  }
  {  // margin just short: jaguar's trusted posterior says 1.2 vs bound 1.0
    // — 1.2 < 1.25, so the dwell never even starts (the posterior REPLACES
    // jaguar's 2.0 speed prior: a trusted measurement outranks the hint).
    MigFixture f{MigrationConfig{1.25, util::Duration(30000),
                                 util::Duration(100000)}};
    f.orc_.rate["jaguar"] = 1.2;
    CHECK_EQ(f.bound_acquire("S", d, f.id("taddy-1"), t_at(30000)),
             f.id("taddy-1"));
    CHECK_EQ(f.bound_acquire("S", d, f.id("taddy-1"), t_at(1000000)),
             f.id("taddy-1"));
  }
  {  // the DEFAULT policy at the same seam: verbatim keep (the v0.4 kernel).
    StaticFixture f;
    f.opts_.migrate_margin = 1.25;  // seam ON — the default target is `bound`
    AffinityIndex& aff = *f.aff_;
    BackendRegistry& reg = *f.reg_;
    aff.index("S", d, reg.by_name("taddy-1")->id, t_at(0));
    RouteRequest r{llmp::core::SessionKey{std::string("S")}, &d, "m",
                   t_at(500000), {}};
    auto res = f.router_->try_acquire(r, util::indefinite(),
                                      [](std::variant<Lease, Reject>) {});
    auto* l = std::get_if<Lease>(&res);
    REQUIRE(l != nullptr);
    CHECK_EQ(l->backend(), reg.by_name("taddy-1")->id);
  }
}

TEST(changing_target_restarts_the_dwell) {
  // "Sustained" means sustained AGAINST the box we would actually move to:
  // 10 s of margin toward taddy-2, then the leader flips to jaguar — the
  // clock resets and the move happens a FULL dwell after the flip.
  MigFixture f{MigrationConfig{1.25, util::Duration(30000),
                               util::Duration(100000)}};
  const BackendId jag = f.id("jaguar"), t1 = f.id("taddy-1");
  const json::Value v = chat_body("hello");
  const PromptDigest d = digest_of(v);

  f.orc_.rate["taddy-2"] = 5.0;  // 1.25 exactly = margin ≥ threshold (>=)
  CHECK_EQ(f.bound_acquire("S", d, t1, t_at(10000)), t1);  // dwell → t2 starts
  // The world flips at t=20 s: taddy-2's posterior vanishes, jaguar leads.
  f.orc_.rate.erase("taddy-2");
  f.orc_.rate["jaguar"] = 10.0;  // 2.5 ≥ 1.25
  CHECK_EQ(f.bound_acquire("S", d, t1, t_at(20000)), t1);   // dwell → jag starts
  CHECK_EQ(f.bound_acquire("S", d, t1, t_at(39000)), t1);   // 19 s vs jaguar
  CHECK_EQ(f.bound_acquire("S", d, t1, t_at(50000)), jag);  // 30 s vs jaguar
}

TEST(witness_table_is_bounded_and_fifo_loss_only_costs_the_streak) {
  // Cap 1024 sessions (decision #39: bounded state). Session A starts a
  // dwell; 1100 other bound sessions churn through and FIFO-evict A's
  // witness. A's next veto therefore restarts its dwell (a lost streak,
  // never an incorrect admit — the eviction doctrine), and A moves exactly
  // one FULL dwell after that restart.
  MigFixture f{MigrationConfig{1.25, util::Duration(1000),
                               util::Duration(100000)}};
  const BackendId jag = f.id("jaguar"), t1 = f.id("taddy-1"),
                  t2 = f.id("taddy-2");
  const json::Value va = chat_body("session a");
  const PromptDigest da = digest_of(va);

  f.orc_.rate["jaguar"] = 40.0;
  CHECK_EQ(f.bound_acquire("A", da, t1, t_at(0)), t1);  // A's dwell starts

  for (int i = 0; i < 1100; ++i) {  // churn (fake clock stays monotone)
    const json::Value v = chat_body("churn " + std::to_string(i));
    const PromptDigest d = digest_of(v);
    CHECK_EQ(f.bound_acquire("C" + std::to_string(i), d, t2, t_at(i + 1)), t2);
  }

  // t=1100 ms: A's streak would have finished (dwell 1000 ms) — if its
  // witness had survived 1100 insertions. It was evicted, so no move:
  CHECK_EQ(f.bound_acquire("A", da, t1, t_at(1100)), t1);
  // …and one full dwell after the RESTART, A moves. The cap costs a streak,
  // nothing more.
  CHECK_EQ(f.bound_acquire("A", da, t1, t_at(2100)), jag);
}

TEST_MAIN()

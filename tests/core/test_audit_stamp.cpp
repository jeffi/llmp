// core.md §2 "The audit rides the same seam" + §3 — the M7.1 placement audit at
// the kernel (llmp-spec §5.4 `start.tune`, §7.1 "Audit", decision #40). What is
// load-bearing here is that the audit is a BYPRODUCT:
//   * a --tune=measured decision stamps WHY its box won, in the same score that
//     priced it (via, runner, ratio, price), plus what the two naive baselines
//     would have paid for the same admit (alt_hint, alt_rr) and whether their
//     box differed (div_hint, div_rr);
//   * the SAME policy with the same traffic at a lower tier decides IDENTICALLY
//     and stamps NOTHING — the freeze is about the record, and a byproduct that
//     moved one decision would invalidate the explanation it is part of;
//   * a path that makes no choice (a binding affinity kept) is still PRICED: it
//     stamps the kept box's own score with `keep` set and no runner-up, because
//     a keep billed a real score and an audit that cannot show it leaves the
//     prefix-caching fleet's majority traffic unexplained; at a lower tier the
//     same keep still stamps NOTHING (the freeze covers priced keeps too);
//     a path that moves a session (the veto) IS a decision: it
//     stamps and it emits EvTuneMigrate with the ratio it compared;
//   * a re-decide (a queued ticket resolving) stamps too, and a lone candidate
//     prices its baselines without inventing a runner-up.
// Fake clock, one thread, fake oracle. End-to-end on real binaries is
// tests/integration/test_audit_measured.
#include "core_test.hpp"

#include <llmp/core/policy.hpp>
#include <llmp/util/options.hpp>

#include <cmath>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

using namespace coretest;
using llmp::core::AffinityIndex;
using llmp::core::MeasuredPolicy;
using llmp::core::MigrationConfig;
using llmp::core::PlacementOracle;
using llmp::core::RateEst;
using llmp::core::TuneStamp;
namespace util = llmp::util;

// An audit test's value is the CLAIM attached to each number, and the testkit's
// CHECK has no message slot: compare the boolean and let the message name the
// claim ("the hint's box is priced, not free") instead of leaving a bare false.
#define CHECK_MSG(expr, msg) CHECK_EQ_MSG(static_cast<bool>(expr), true, msg)

namespace {

// name → trusted posterior level (absent ⇒ the cold prior stands). σ stays 0,
// so every score below is a raw rate and the arithmetic is exact.
struct FakeOracle final : PlacementOracle {
  std::map<std::string, double> rate;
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

struct Spec {
  const char* name;
  double speed;   // the operator's hint
  double belief;  // 0 = no posterior at all
};

// A fleet of `spec` backends (1 slot each) on MeasuredPolicy at ONE tune tier.
// The policy is the same class at every tier on purpose: the audit flag, not
// the scorer, is what differs between an explaining fleet and a quiet one.
class AuditFixture {
 public:
  AuditFixture(util::TuneLevel tier, std::vector<Spec> spec,
               MigrationConfig mc = {}) {
    int port = 18001;
    for (const Spec& s : spec) {
      util::BackendOpt b;
      b.name = s.name;
      b.host = "127.0.0.1";
      b.port = static_cast<uint16_t>(port++);
      b.slots = 1;
      b.speed = s.speed;
      opts_.backends.push_back(std::move(b));
    }
    opts_.tune = tier;
    opts_.migrate_margin = mc.margin;
    opts_.migrate_dwell = mc.dwell;
    opts_.migrate_cooldown = mc.cooldown;
    for (const Spec& s : spec)
      if (s.belief > 0.0) orc_.rate[s.name] = s.belief;
    reg_.emplace(opts_);
    aff_.emplace(AffinityIndex::Config{opts_.session_ttl, opts_.max_bindings});
    pol_.emplace(*aff_, opts_, &orc_, mc);
    router_.emplace(*reg_, *aff_, *pol_, opts_, &sink_, nullptr);  // dies first
    for (Backend* b : reg_->all())
      router_->on_health(b->id, true, "probe ok", t_at(0));
  }

  BackendId id(std::string_view name) {
    Backend* b = reg_->by_name(name);
    REQUIRE(b != nullptr);
    return b->id;
  }

  // One unbound admit for `session` at `at_ms`: the box it landed on plus the
  // stamp the Lease carried out of L3. The lease releases on return — the
  // audit keeps a copy of a fact, which is all an audit ever needs.
  struct Outcome {
    BackendId backend = 0;
    TuneStamp stamp;
  };
  Outcome acquire(const std::string& session, int64_t at_ms) {
    return admit(session, nullptr, t_at(at_ms));
  }
  // A bound admit: the index points `session` at `bound` (what §4.3 step 6
  // leaves behind), so the kernel either keeps the binding or the veto moves.
  Outcome bound_acquire(const std::string& session, const PromptDigest& d,
                        BackendId bound, int64_t at_ms) {
    aff_->index(session, d, bound, t_at(at_ms));
    return admit(session, &d, t_at(at_ms));
  }
  // A lease HELD, to fill a slot so the next request has to queue.
  std::optional<Lease> acquire_held(const std::string& session, int64_t at_ms) {
    RouteRequest r{llmp::core::SessionKey{session}, nullptr, "m", t_at(at_ms), {}};
    auto res = router_->try_acquire(r, util::indefinite(),
                                    [](std::variant<Lease, Reject>) {});
    auto* l = std::get_if<Lease>(&res);
    if (l == nullptr) return std::nullopt;
    std::optional<Lease> held;
    held.emplace(std::move(*l));
    return held;
  }
  // Queue a request (no free candidate): the ticket's AdmitFn records the
  // outcome, so a later release resolves it — stamp and all.
  void queue(const std::string& session, int64_t at_ms) {
    RouteRequest r{llmp::core::SessionKey{session}, nullptr, "m", t_at(at_ms), {}};
    auto res = router_->try_acquire(r, util::indefinite(),
                                    [this](std::variant<Lease, Reject> v) {
                                      const auto* l = std::get_if<Lease>(&v);
                                      resolved = l != nullptr;
                                      admitted = l != nullptr ? l->backend() : 0;
                                      stamped = l ? l->tune_stamp() : TuneStamp{};
                                    });
    REQUIRE_MSG(std::holds_alternative<TicketId>(res),
                "expected a queued ticket, not an immediate admit");
  }

  FakeOracle orc_;
  Options opts_;
  RecSink sink_;
  bool resolved = false;
  BackendId admitted = 0;
  TuneStamp stamped;
  std::optional<BackendRegistry> reg_;
  std::optional<AffinityIndex> aff_;
  std::optional<MeasuredPolicy> pol_;
  std::optional<Router> router_;

 private:
  Outcome admit(const std::string& session, const PromptDigest* d,
                TimePoint now) {
    RouteRequest r{llmp::core::SessionKey{session}, d, "m", now, {}};
    auto res = router_->try_acquire(r, util::indefinite(),
                                    [](std::variant<Lease, Reject>) {});
    auto* l = std::get_if<Lease>(&res);
    REQUIRE_MSG(l != nullptr, "admit did not produce a lease");
    return Outcome{l->backend(), l->tune_stamp()};
  }
};

bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }

// "truth" MEASURED 200 while its hint says 1; "loud" has no measurement and a
// hint of 100. The measurements and the operator's words disagree on purpose:
// the stamp has to name both the winner's reason and the box the hint wanted.
const std::vector<Spec> kRival{{"loud", 100.0, 0.0}, {"truth", 1.0, 200.0}};

}  // namespace

TEST(a_measured_decision_stamps_why_and_prices_the_alternatives) {
  AuditFixture f{util::TuneLevel::Measured, kRival};
  const AuditFixture::Outcome o = f.acquire("S", 1000);

  CHECK_EQ(o.backend, f.id("truth"));
  CHECK_EQ_MSG(o.stamp.via, 2, "a cold bin filled by the posterior says belief");
  CHECK_MSG(near(o.stamp.price, 200.0), "the stamp's price IS the score");
  CHECK_EQ(o.stamp.runner, f.id("loud"));
  CHECK_EQ(o.stamp.runner_name, std::string("loud"));
  CHECK_MSG(near(o.stamp.ratio, 2.0), "winner ÷ runner-up, same scoring");
  // The naive baselines, priced by the SAME score that priced the winner: the
  // hint argmax is "loud" (100/(0+1)) and the rotation starts at the first
  // backend. Both disagree with the measured choice, and both are cheaper.
  CHECK_MSG(near(o.stamp.alt_hint, 100.0), "the hint's box is priced, not free");
  CHECK_MSG(near(o.stamp.alt_rr, 100.0), "the rr pick is priced too");
  CHECK_TRUE(o.stamp.div_hint);
  CHECK_TRUE(o.stamp.div_rr);
  // No event at this layer: a stamp is a fact on the LEASE, and the proxy is
  // what puts it on the bus. Only a move announces itself from core.
  CHECK_EQ(f.sink_.template count<status::EvTuneMigrate>(), size_t{0});
}

TEST(the_same_policy_at_a_lower_tier_decides_identically_and_says_nothing) {
  // THE FREEZE at the kernel: identical fleet, identical policy class,
  // identical traffic — only the tier flag differs. The decisions must match
  // request for request (an audit byproduct that moved one would invalidate
  // the explanation it belongs to), and the lower tier's records stay empty.
  AuditFixture on{util::TuneLevel::Measured, kRival};
  AuditFixture off{util::TuneLevel::Cache, kRival};
  for (int i = 0; i < 5; ++i) {
    const AuditFixture::Outcome a = on.acquire("S", 1000 + 100 * i);
    const AuditFixture::Outcome b = off.acquire("S", 1000 + 100 * i);
    CHECK_EQ_MSG(a.backend, b.backend,
                 "the audit changed a decision at step " + std::to_string(i));
    if (i == 0) CHECK_EQ(a.stamp.via, 2);  // the measured fleet does explain
    CHECK_EQ_MSG(b.stamp.via, 0, "a lower tier stamped a decision");
    CHECK_EQ(b.stamp.runner, BackendId{0});
    CHECK_EQ(b.stamp.price, 0.0);
    CHECK_EQ(b.stamp.alt_hint, 0.0);
    CHECK_EQ(b.stamp.alt_rr, 0.0);
    CHECK_FALSE(b.stamp.div_hint);
    CHECK_FALSE(b.stamp.div_rr);
  }
  // A KEPT binding is priced at the top tier and silent at the lower one. The
  // freeze has to reach the priced keep: an audit that only QUIET tiers omit
  // would make a cache-tier fleet's own log the odd one out, and the tier flag
  // would be leaking into what a fleet records about itself.
  const json::Value v = chat_body("same prefix, twice");
  const PromptDigest d = digest_of(v);
  const AuditFixture::Outcome ka = on.bound_acquire("S", d, on.id("truth"), 2000);
  const AuditFixture::Outcome kb = off.bound_acquire("S", d, off.id("truth"), 2000);
  CHECK_EQ_MSG(ka.backend, kb.backend, "a priced keep changed the decision");
  CHECK_MSG(ka.stamp.keep, "the measured tier prices the box it kept");
  CHECK_EQ(ka.stamp.via, 2);
  CHECK_EQ(kb.stamp.via, 0);
  CHECK_EQ_MSG(kb.stamp.price, 0.0, "a lower tier priced a keep");
  CHECK_FALSE(kb.stamp.keep);
}

TEST(an_unmeasured_fleet_stamps_the_prior_and_agrees_with_the_hint) {
  // All-cold is the lower tiers' doctrine at the TOP tier (decision #39): the
  // tuner knows nothing, so it runs §7.1 verbatim, the hint's argmax wins, and
  // the stamp says `prior` with both baselines in agreement. An audit that
  // invents divergence is as wrong as one that hides real divergence.
  AuditFixture f{util::TuneLevel::Measured,
                 {{"loud", 100.0, 0.0}, {"quiet", 1.0, 0.0}}};
  const AuditFixture::Outcome o = f.acquire("S", 1000);
  CHECK_EQ(o.backend, f.id("loud"));
  CHECK_EQ(o.stamp.via, 3);
  CHECK_MSG(near(o.stamp.price, 100.0), "the cold prior, verbatim");
  CHECK_FALSE(o.stamp.div_hint);
  CHECK_FALSE(o.stamp.div_rr);
  CHECK_MSG(near(o.stamp.alt_hint, o.stamp.price), "the hint chose the winner");
  CHECK_MSG(near(o.stamp.alt_rr, o.stamp.price), "so did the rotation");
}

TEST(the_rr_cursor_follows_reality_and_never_steers) {
  // The baseline's rotation continues from wherever the tuner actually put the
  // last request. Three boxes, one clear winner: placement is the same box
  // every time while the baseline's pick MOVES (the first box, then the box
  // after the winner) — a witness to the rotation, never a participant in it.
  AuditFixture f{util::TuneLevel::Measured,
                 {{"loud", 100.0, 0.0}, {"truth", 1.0, 200.0},
                  {"third", 50.0, 0.0}}};
  const AuditFixture::Outcome a = f.acquire("S", 1000);
  const AuditFixture::Outcome b = f.acquire("S", 2000);
  const AuditFixture::Outcome c = f.acquire("S", 3000);
  CHECK_EQ(a.backend, f.id("truth"));
  CHECK_EQ(b.backend, f.id("truth"));
  CHECK_EQ(c.backend, f.id("truth"));
  CHECK_MSG(near(a.stamp.alt_rr, 100.0),
            "the rotation starts at the first box");
  CHECK_MSG(near(b.stamp.alt_rr, 50.0),
            "after an admit on truth its next turn is the box after it");
  CHECK_MSG(near(c.stamp.alt_rr, 50.0), "the cursor tracks admits, not requests");
  CHECK_TRUE(b.stamp.div_rr);
  // The hint baseline is the STATIC formula, so it never moves: that is the
  // policy that knows nothing except the operator's words.
  CHECK_MSG(near(a.stamp.alt_hint, 100.0), "");
  CHECK_MSG(near(c.stamp.alt_hint, 100.0), "");
}

TEST(a_kept_binding_is_priced_not_chosen_and_a_veto_stamps_the_move) {
  // A KEEP IS BILLED, NOT DECIDED. Affinity outranks scoring, so nothing was
  // chosen: no runner-up, no baselines, no divergence. But the session was
  // admitted to a box at a price, and this workload is what a prefix-caching
  // fleet mostly runs, so the audit that omitted it left the majority of the
  // fleet's traffic unexplained. The veto that DOES move a session made a
  // choice — its stamp names the box it moved to and the ratio it compared,
  // and the fact goes on the bus.
  AuditFixture f{util::TuneLevel::Measured, {{"bound", 1.0, 0.0},
                                             {"fast", 2.0, 40.0}},
                 MigrationConfig{1.25, util::Duration(30000),
                                 util::Duration(100000)}};
  const json::Value v = chat_body("keep me warm");
  const PromptDigest d = digest_of(v);
  const BackendId bnd = f.id("bound");

  // t = 0 and t = 20 s: the 40× margin is met both times, but 30 s of dwell
  // must be survived, so both admits keep the binding.
  CHECK_EQ(f.bound_acquire("S", d, bnd, 0).backend, bnd);
  const AuditFixture::Outcome kept = f.bound_acquire("S", d, bnd, 20000);
  CHECK_EQ(kept.backend, bnd);
  CHECK_MSG(kept.stamp.keep, "a kept binding must say it was kept");
  CHECK_EQ(kept.stamp.via, 3);  // the cold prior priced it: no posterior, no bin
  // The price IS the score a choice would have charged this box: speed 1.0 at
  // one active stream. Read it as a lower bound like any other priced row.
  CHECK_MSG(near(kept.stamp.price, 1.0),
            "a keep billed at anything but the kept box's score is not the "
            "number placement charged");
  // And NOTHING that a keep did not compare.
  CHECK_EQ(kept.stamp.runner, BackendId{0});
  CHECK_MSG(kept.stamp.runner_name.empty(), "a keep has no runner-up");
  CHECK_MSG(near(kept.stamp.ratio, 0.0), "a keep compared no rival");
  CHECK_MSG(near(kept.stamp.alt_hint, 0.0), "a keep priced no hint baseline");
  CHECK_MSG(near(kept.stamp.alt_rr, 0.0), "a keep priced no rotation baseline");
  CHECK_FALSE(kept.stamp.div_hint);
  CHECK_FALSE(kept.stamp.div_rr);
  CHECK_EQ(f.sink_.template count<status::EvTuneMigrate>(), size_t{0});

  // t = 31 s: the margin held THROUGH the dwell. The move is a decision.
  const AuditFixture::Outcome moved = f.bound_acquire("S", d, bnd, 31000);
  CHECK_EQ(moved.backend, f.id("fast"));
  CHECK_EQ(moved.stamp.via, 2);  // the target's rate came from its belief
  CHECK_MSG(moved.stamp.price > 0.0, "a move without a price explains nothing");
  CHECK_EQ(moved.stamp.runner, bnd);  // the box it left is the runner-up
  CHECK_MSG(moved.stamp.ratio >= 1.25,
            "the ratio that fired the veto is the ratio published");
  const auto* mig = f.sink_.template last<status::EvTuneMigrate>();
  REQUIRE(mig != nullptr);
  CHECK_EQ(mig->from, std::string("bound"));
  CHECK_EQ(mig->to, std::string("fast"));
  CHECK_MSG(near(mig->ratio, moved.stamp.ratio),
            "one comparison, one number, on the lease AND the bus");
}

TEST(a_redecide_stamps_and_a_lone_candidate_invents_no_runner_up) {
  // One box, one slot: A holds it, B queues behind, A releases and the ticket
  // pass RE-DECIDES. A re-decide is a decision — it stamps — but with no rival
  // there is no runner-up and no ratio, while both baselines still price the
  // only box they could have chosen.
  AuditFixture f{util::TuneLevel::Measured, {{"only", 20.0, 80.0}}};
  std::optional<Lease> held = f.acquire_held("A", 1000);
  REQUIRE(held.has_value());
  CHECK_EQ(held->backend(), f.id("only"));

  f.queue("B", 2000);
  CHECK_EQ(f.sink_.template count<status::EvQueue>(), size_t{1});

  held.reset();  // the slot frees; the ticket pass admits B on the same box
  REQUIRE(f.resolved);
  CHECK_EQ(f.admitted, f.id("only"));
  CHECK_EQ(f.stamped.via, 2);
  CHECK_MSG(f.stamped.price > 0.0, "the re-decide priced its pick");
  CHECK_EQ(f.stamped.runner, BackendId{0});
  CHECK_EQ(f.stamped.ratio, 0.0);  // no rival ⇒ no ratio, never a fake 1.0
  CHECK_MSG(near(f.stamped.alt_hint, f.stamped.price),
            "the hint had exactly one box too");
  CHECK_MSG(near(f.stamped.alt_rr, f.stamped.price), "");
  CHECK_FALSE(f.stamped.div_hint);
  CHECK_FALSE(f.stamped.div_rr);
}

TEST_MAIN()

// core.md §3 test_load_policy — M6d load tier (llmp-spec §7.1, self-tuning.md
// §15): score(b) = predicted effective throughput tokens_est ÷ T(b) built
// from tps@k_after, uncached-prefill and bound-queue terms. The load-bearing
// doctrines pinned here:
//   * ALL-COLD is the §7.1 value BIT-IDENTICALLY (same division, same warm
//     multiply — the doctrine, not an approximation), including slots > 8
//     where tps_at cannot answer (cold prior speed/k is UNCLAMPED);
//   * a hot tps@k replaces the cold prior for exactly that k (k_after =
//     active+1), other k keep the prior — per-bin congestion is the curve;
//   * the prefill term charges (canonical − hit_bytes)/4 ÷ prefill_tps and
//     hit_bytes apply ONLY to the affinity backend (others honestly re-
//     prefill); omitted entirely when prefill is cold or there is no digest;
//   * the queue term is queued_hint·(tokens_est/tps)/slots;
//   * filters run before any oracle read (score is under L3);
//   * #41 FREEZE: the t_pre line ends `+ prefill_floor_s(b, req)` and that
//     hook DEFAULTS 0.0 — this tier never asks the oracle a floor and an
//     answer there must never move a load double (`x + 0.0 == x` is an
//     IEEE-exact statement, see freeze_the_floor_hook_defaults_to_zero).
// The oracle here is a fake; the PerfModel adapter and end-to-end placement
// are pinned by tests/integration/test_tune_load.
#include "core_test.hpp"

#include <llmp/core/policy.hpp>
#include <llmp/util/options.hpp>

#include <map>
#include <string>

using namespace coretest;
using llmp::core::AffinityIndex;
using llmp::core::AffinityInfo;
using llmp::core::Backend;
using llmp::core::HealthState;
using llmp::core::LoadPolicy;
using llmp::core::PlacementOracle;
using llmp::core::PromptDigest;
using llmp::core::RouteRequest;
using llmp::core::StaticWeightPolicy;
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

// name → k → hot tps; name → hot prefill tps; gen > 0 ⇒ hot tokens_est.
// `calls` counts EVERY read: filtered candidates must produce zero.
struct FakeOracle final : PlacementOracle {
  std::map<std::string, std::map<int, double>> tps;
  std::map<std::string, double> prefill;
  double gen = 0.0;
  mutable int calls = 0;
  // #41 freeze fence: answers NOTHING about floors — the explicit spelling
  // of the pre-#41 oracle surface (the defaulted virtual). Freeze tests
  // depend on this fake never answering prefill_floor: the load tier must
  // not buy a floor with it, and must not even ask.
  bool prefill_floor(std::string_view, double&) const override {
    return false;
  }
  bool tps_at(std::string_view n, int k, double& out) const override {
    ++calls;
    auto it = tps.find(std::string(n));
    if (it == tps.end()) return false;
    auto kt = it->second.find(k);
    if (kt == it->second.end()) return false;
    out = kt->second;
    return out > 0.0;
  }
  bool prefill_tps(std::string_view n, double& out) const override {
    ++calls;
    auto it = prefill.find(std::string(n));
    if (it == prefill.end()) return false;
    out = it->second;
    return out > 0.0;
  }
  bool gen_tokens(double& out) const override {
    ++calls;
    if (gen <= 0.0) return false;
    out = gen;
    return true;
  }
};

struct Fixture {
  AffinityIndex idx{AffinityIndex::Config{std::chrono::hours(1), 64}};
  util::Options opts;  // §7.1 defaults (penalty 0.25, reserve 600 s)
  StaticWeightPolicy base{idx, opts};
};

RouteRequest req_of(std::string session, TimePoint now,
                    const PromptDigest* dig = nullptr,
                    AffinityInfo aff = {}) {
  RouteRequest r{llmp::core::SessionKey{std::move(session)}, dig, "m", now, {}};
  r.affinity = aff;
  return r;
}

// Manual digest (§6.2 invariant not needed: score() only reads canonical
// length + chain size through the Router-stamped affinity.hit_bytes).
PromptDigest digest_of_len(size_t len, size_t chain_entries) {
  PromptDigest d;
  d.canonical = std::string(len, 'c');
  for (size_t i = 0; i < chain_entries; ++i) d.chain.push_back(util::Hash2{});
  d.full = util::Hash2{};
  return d;
}

}  // namespace

TEST(all_cold_is_bit_identical_to_static) {
  Fixture f;
  FakeOracle empty;
  util::Options off_reserve = f.opts;
  off_reserve.cache_reserve = std::chrono::seconds(0);  // penalty window off
  StaticWeightPolicy base2{f.idx, off_reserve};

  // Every shape: idle, busy, warm-penalized, the slot cap far beyond the
  // perf bins (k=11: tps_at can never answer — prior must be exact §7.1),
  // plus every filter.
  const PromptDigest dig = digest_of_len(4000, 4);
  const RouteRequest plain = req_of("S", t_at(0));
  const RouteRequest warmhit =
      req_of("S", t_at(0), &dig, AffinityInfo{1U, 3, 3072});  // cold: ignored
  const RouteRequest blacklisted = [] { RouteRequest r = req_of("S", t_at(0));
                                                 r.exclude = {1U}; return r; }();

  Backend wide = bare(9, "wide", 8.0, 16);
  wide.active = 10;  // k_after 11 > max_bins 8
  for (const RouteRequest* rr : {&plain, &warmhit, &blacklisted}) {
    for (const bool nores : {false, true}) {
      const StaticWeightPolicy& b = nores ? base2 : f.base;
      LoadPolicy pol{f.idx, nores ? off_reserve : f.opts, &empty};
      LoadPolicy no_orc{f.idx, nores ? off_reserve : f.opts, nullptr};
      const Backend cands[] = {
          bare(1, "a", 100.0, 2), bare(2, "b", 0.25, 1),
          [&] { auto x = bare(3, "c", 40.0, 4); x.active = 3; return x; }(),
          wide,
          [&] { auto x = bare(4, "d", 2.0, 2);
                x.warm_holder = std::string("OTHER");
                x.warm_since = t_at(0); return x; }(),
          bare(5, "e", 10.0, 2, HealthState::Unknown),
          bare(6, "f", 10.0, 2, HealthState::Unhealthy),
          [&] { auto x = bare(7, "g", 10.0, 2); x.active = 2; return x; }(),
      };
      for (const Backend& c : cands) {
        // EXACT doubles — no epsilon: the cold path runs the same ops.
        CHECK_EQ_MSG(pol.score(c, *rr), b.score(c, *rr),
                     std::string("cold mismatch on ") + c.cfg.name);
        CHECK_EQ_MSG(no_orc.score(c, *rr), b.score(c, *rr),  // null oracle
                     std::string("null-oracle mismatch on ") + c.cfg.name);
      }
    }
  }
}

TEST(hot_tps_at_k_after_replaces_the_prior_for_that_k_only) {
  Fixture f;
  FakeOracle src;
  src.tps["a"][2] = 30.0;   // measured congestion at k=2
  src.tps["a"][1] = 99.0;   // must NOT leak into a k=2 decision (or k=3)
  LoadPolicy pol{f.idx, f.opts, &src};

  Backend a = bare(1, "a", 100.0, 4);
  a.active = 1;  // k_after 2 ⇒ hot 30 (prior would be 50)
  CHECK_EQ(pol.score(a, req_of("S", t_at(0))), 30.0);
  a.active = 2;  // k_after 3 ⇒ no bin ⇒ cold prior 100/3
  CHECK_EQ(pol.score(a, req_of("S", t_at(0))), 100.0 / 3.0);
  a.active = 0;  // k_after 1 ⇒ hot 99
  CHECK_EQ(pol.score(a, req_of("S", t_at(0))), 99.0);
  // Warm penalty multiplies the MEASURED rate (formula shape unchanged):
  a.active = 1;
  a.warm_holder = std::string("OTHER");
  a.warm_since = t_at(0);
  CHECK_EQ(pol.score(a, req_of("S", t_at(0))), 30.0 * 0.25);
  // k_after may exceed the oracle's whole address space (max_bins 8): the
  // REAL PerfModel could never answer k=11 — the cold prior must be §7.1.
  Backend jag = bare(2, "jag", 100.0, 16);
  jag.active = 10;
  CHECK_EQ(pol.score(jag, req_of("S", t_at(0))), 100.0 / 11.0);
}

TEST(prefill_term_charges_only_the_affinity_backend) {
  Fixture f;
  FakeOracle src;
  src.prefill["a"] = 1000.0;  // tok/s
  src.prefill["b"] = 1000.0;
  src.tps["a"][1] = 100.0;
  src.tps["b"][1] = 100.0;    // same decode rate ⇒ the prefill term decides
  LoadPolicy pol{f.idx, f.opts, &src};

  const PromptDigest dig = digest_of_len(4000, 4);
  Backend a = bare(1, "a", 100.0, 4);
  Backend b = bare(2, "b", 100.0, 4);

  // Affinity HIT on "a" at 3072 of 4000 bytes: a pays 928/4 = 232 tokens,
  // b honestly pays 1000. tokens_est cold ⇒ 128; decode 1.28 s on both.
  const RouteRequest hit = req_of("S", t_at(0), &dig, AffinityInfo{1U, 3, 3072});
  CHECK_EQ(pol.score(a, hit), 128.0 / (128.0 / 100.0 + 232.0 / 1000.0));
  CHECK_EQ(pol.score(b, hit), 128.0 / (128.0 / 100.0 + 1000.0 / 1000.0));
  CHECK(pol.score(a, hit) > pol.score(b, hit));  // warm box wins on arithmetic
  // No hit (unbound request): BOTH pay full prefill — identical scores.
  const RouteRequest nohit = req_of("S", t_at(0), &dig, AffinityInfo{});
  CHECK_EQ(pol.score(a, nohit), pol.score(b, nohit));
  // Hit stamped for ANOTHER backend id: nobody gets the discount.
  const RouteRequest stray = req_of("S", t_at(0), &dig, AffinityInfo{7U, 3, 3072});
  CHECK_EQ(pol.score(a, stray), 128.0 / (128.0 / 100.0 + 1000.0 / 1000.0));
  // Hot gen_tokens rescales decode but NOT prefill arithmetic (honest mix):
  src.gen = 64.0;
  CHECK_EQ(pol.score(a, hit), 64.0 / (64.0 / 100.0 + 232.0 / 1000.0));
  // No digest (queued-ticket synth path): no prefill term even when hot ⇒
  // the pure-rate path (a: hot tps@1 = 100).
  const RouteRequest synth = req_of("S", t_at(0), nullptr, {});
  CHECK_EQ(pol.score(a, synth), 100.0);
}

TEST(queue_term_prices_the_bound_fifo_wait) {
  Fixture f;
  FakeOracle src;
  src.tps["a"][1] = 64.0;
  src.gen = 64.0;  // tokens_est = 64 ⇒ one mean turn = 1 s
  LoadPolicy pol{f.idx, f.opts, &src};

  Backend a = bare(1, "a", 100.0, 2);
  CHECK_EQ(pol.score(a, req_of("S", t_at(0))), 64.0);  // queued 0: pure rate
  a.queued_hint = 2;  // 2 waiters × 1 s ÷ 2 slots = 1 s ahead ⇒ T 2 s ⇒ 32
  CHECK_EQ(pol.score(a, req_of("S", t_at(0))), 32.0);
  // The wait is per-backend: a busy-queued box must lose to an idle one the
  // cold law would have tied (same speed hint, same active).
  Backend b = bare(2, "b", 100.0, 2);
  CHECK(pol.score(b, req_of("S", t_at(0))) > pol.score(a, req_of("S", t_at(0))));
}

TEST(filters_short_circuit_before_the_oracle) {
  Fixture f;
  FakeOracle src;
  src.tps["a"][1] = 4.0;
  src.prefill["a"] = 1000.0;
  src.gen = 10.0;
  LoadPolicy pol{f.idx, f.opts, &src};
  Backend full = bare(1, "a", 100.0, 1);
  full.active = 1;
  CHECK_EQ(pol.score(full, req_of("S", t_at(0))), -1.0);
  CHECK_EQ(pol.score(bare(1, "a", 100.0, 2, HealthState::Unhealthy),
                     req_of("S", t_at(0))), -1.0);
  RouteRequest ex = req_of("S", t_at(0));
  ex.exclude = {1U};
  CHECK_EQ(pol.score(bare(1, "a", 100.0, 2), ex), -1.0);
  CHECK_EQ(src.calls, 0);  // no leaf reads bought on non-candidates
  CHECK_EQ(pol.score(bare(1, "a", 100.0, 2), req_of("S", t_at(0))), 4.0);
  CHECK(src.calls > 0);    // and reads DO happen for real candidates
}

// FREEZE FENCE — decision #41. The floor term entered the t_pre line through
// a hook that defaults to 0.0, and FakeOracle above answers NOTHING about
// floors — that IS the pre-#41 oracle surface, so the doubles pinned here are
// exactly the ones #41 inherited. If the floor term ever becomes
// unconditional, or a measured-tier override ever leaks into the load tier's
// virtual table, THIS test fails loudly.
TEST(freeze_the_floor_hook_defaults_to_zero) {
  Fixture f;
  FakeOracle src;  // hot everything the pre-#41 oracle could be…
  src.tps["a"][1] = 100.0;
  src.prefill["a"] = 1000.0;
  src.gen = 64.0;
  const LoadPolicy pol{f.idx, f.opts, &src};

  const PromptDigest dig = digest_of_len(4000, 4);
  const RouteRequest hit = req_of("S", t_at(0), &dig, AffinityInfo{1U, 3, 3072});
  const RouteRequest full = req_of("S", t_at(0), &dig, AffinityInfo{1U, 3, 4000});
  const Backend a = bare(1, "a", 100.0, 4);
  // This file's pinned prefill shape, double-for-double from
  // prefill_term_charges_only_the_affinity_backend: t_pre = uncached/pt,
  // NO floor.
  CHECK_EQ(pol.score(a, hit), 64.0 / (64.0 / 100.0 + 232.0 / 1000.0));
  // A full hit still takes the PURE-RATE shortcut: t_pre stays exactly +0.0
  // — the hook answers 0.0 and `x + 0.0 == x` (IEEE round-to-nearest), so
  // the `t_pre == 0.0` branch is untouched at this tier.
  CHECK_EQ(pol.score(a, full), 100.0);
  // And the all-cold equivalence to §7.1 still holds on the hook path.
  FakeOracle empty;
  const LoadPolicy cold{f.idx, f.opts, &empty};
  CHECK_EQ(cold.score(a, hit), f.base.score(a, hit));
  CHECK_EQ(cold.score(a, full), f.base.score(a, full));
}

TEST_MAIN()

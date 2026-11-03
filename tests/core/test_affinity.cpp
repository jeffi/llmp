// core.md §3 test_affinity — checkpoint chain resolve semantics (§6.2):
// bind→resolve; deepest-hit wins (two sessions sharing 3 checkpoints diverge
// at the 4th); ambiguity tie → nullopt; TTL expiry; LRU cap eviction order;
// index() shorter-digest REPLACEMENT (§6.3); refs block eviction; Router's
// warm-holder clearing via the core-internal sweep wiring. Fake clock only.
#include "core_test.hpp"

#include <llmp/core/affinity.hpp>
#include <llmp/util/hash.hpp>

#include <string>
#include <vector>

using namespace coretest;
using llmp::core::AffinityIndex;
using llmp::core::Binding;
using llmp::core::EvictReason;
using llmp::core::PromptDigest;

namespace {
util::Hash2 H(std::string s) {
  return llmp::util::hash2(std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(s.data()),  // NOLINT
      s.size()));
}

// Manual digest: checkpoints c0..cn with full == deepest (§6.2 invariant).
PromptDigest chain(std::vector<std::string> cps) {
  PromptDigest d;
  for (const auto& c : cps) d.chain.push_back(H(c));
  d.full = d.chain.back();
  d.canonical = cps.back();
  return d;
}

}  // namespace

TEST(bind_then_resolve_hit) {
  AffinityIndex idx{AffinityIndex::Config{std::chrono::seconds(1000), 64}};
  const auto d = chain({"blk1", "blk2"});
  idx.index("pA", d, /*backend=*/2, t_at(10));
  const auto hit = idx.resolve(d, t_at(11));
  REQUIRE(hit.has_value());
  CHECK_EQ(hit->backend, BackendId{2});
  CHECK_EQ(hit->session_id, std::string("pA"));
  CHECK_EQ(idx.size(), size_t{1});
  // Unknown digests resolve to nothing (header/never-seen sessions never hit):
  CHECK_FALSE(idx.resolve(chain({"unseen"}), t_at(12)).has_value());
}

TEST(deepest_hit_wins_two_sessions_diverging_at_the_fourth) {
  AffinityIndex idx{AffinityIndex::Config{std::chrono::seconds(1000), 64}};
  const auto dA = chain({"c0", "c1", "c2", "c3-A"});
  const auto dB = chain({"c0", "c1", "c2", "c3-B"});
  idx.index("pA", dA, 1, t_at(10));
  idx.index("pB", dB, 2, t_at(10));
  // Full A digest → deepest checkpoint c3-A is uniquely A's → A wins.
  const auto ha = idx.resolve(dA, t_at(20));
  REQUIRE(ha.has_value());
  CHECK_EQ(ha->session_id, std::string("pA"));
  CHECK_EQ(ha->backend, BackendId{1});
  // A 3-block prefix shared by both → candidates {A,B}, own-chain depth tied
  // (4 == 4) → nullopt: request goes UNBOUND (load placement), §6.2.
  const auto shared = chain({"c0", "c1", "c2"});
  CHECK_FALSE(idx.resolve(shared, t_at(20)).has_value());
}

TEST(still_tied_candidates_never_win_deepest_own_chain_does) {
  AffinityIndex idx{AffinityIndex::Config{std::chrono::seconds(1000), 64}};
  // A owns a DEEPER chain (4 blocks) than B (3) but both share c2 (B's last).
  idx.index("pA", chain({"c0", "c1", "c2", "c3-A", "c4"}), 1, t_at(10));
  idx.index("pB", chain({"c0", "c1", "c2"}), 2, t_at(10));
  const auto hit = idx.resolve(chain({"c0", "c1", "c2"}), t_at(20));
  REQUIRE(hit.has_value());  // not tied: A's own chain is deeper → A wins
  CHECK_EQ(hit->session_id, std::string("pA"));
}

TEST(ttl_evicts_at_exact_lifetime) {
  AffinityIndex idx{AffinityIndex::Config{std::chrono::seconds(10), 64}};
  const auto d = chain({"blk"});
  idx.index("pA", d, 1, t_at(1000));
  idx.sweep(t_at(1000 + 9999));  // just short of the 10 s lifetime
  CHECK_EQ(idx.size(), size_t{1});
  idx.sweep(t_at(1000 + 10000));  // lifetime EXACTLY reached → expired
  CHECK_EQ(idx.size(), size_t{0});  // (boundary choice pinned: now-last_seen
                                    // >= ttl, core.md §4 ambiguity resolved)
}

TEST(lru_cap_eviction_order_and_events) {
  // §6.3: "Sweep evicts at --session-ttl or beyond --max_bindings (LRU)" —
  // the cap is enforced by sweep(), never by index() itself.
  RecSink sink;
  std::vector<llmp::core::EvictNotice> notices;
  AffinityIndex idx{AffinityIndex::Config{std::chrono::hours(1), 2}, &sink,
                    [&](llmp::core::EvictNotice n) { notices.push_back(n); }};
  idx.index("p-old", chain({"a"}), 1, t_at(100));
  idx.index("p-mid", chain({"b"}), 2, t_at(200));
  idx.index("p-new", chain({"c"}), 3, t_at(300));
  CHECK_EQ(idx.size(), size_t{3});  // over cap until the sweep tick runs
  idx.sweep(t_at(300));             // TTL (1 h) untouched → pure LRU trim
  CHECK_EQ(idx.size(), size_t{2});
  REQUIRE(notices.size() == 1);
  CHECK_EQ(notices[0].session_id, std::string("p-old"));  // least-recently-seen
  CHECK_EQ(static_cast<int>(notices[0].reason), static_cast<int>(EvictReason::Lru));
  CHECK_EQ(notices[0].backend, BackendId{1});
  CHECK_FALSE(idx.resolve(chain({"a"}), t_at(400)).has_value());
  CHECK_TRUE(idx.resolve(chain({"c"}), t_at(400)).has_value());
  const auto* ev = sink.last<status::EvSessionEvicted>();
  REQUIRE(ev != nullptr);
  CHECK_EQ(ev->reason, std::string("lru"));
  // touch() rescues from LRU: p-mid's last_seen passes p-new's, so the next
  // over-cap sweep takes p-new (300 < 500), not the touched binding.
  idx.touch("p-mid", t_at(500));
  idx.index("p-newer", chain({"d"}), 4, t_at(600));  // size 3 > cap 2
  idx.sweep(t_at(600));
  REQUIRE(notices.size() == 2);
  CHECK_EQ(notices[1].session_id, std::string("p-new"));
  CHECK_EQ(static_cast<int>(notices[1].reason), static_cast<int>(EvictReason::Lru));
}

TEST(refs_block_ttl_and_lru_eviction) {
  AffinityIndex idx{AffinityIndex::Config{std::chrono::seconds(10), 1}};
  idx.index("pA", chain({"a"}), 1, t_at(0));
  idx.add_ref("pA");
  idx.sweep(t_at(10000));  // TTL long past for A — refs pin it (§2 "next tick")
  CHECK_EQ(idx.size(), size_t{1});
  idx.index("pB", chain({"b"}), 2, t_at(10000));
  idx.add_ref("pB");
  idx.sweep(t_at(10001));  // cap 1, but both candidates are ref-pinned →
  CHECK_EQ(idx.size(), size_t{2});  // over-cap is tolerated, nothing evicted
  idx.drop_ref("pA");
  idx.sweep(t_at(10001));  // A unpinned + TTL-dead (last_seen 0) → dies;
  CHECK_EQ(idx.size(), size_t{1});  // B fresh (last_seen 10000) survives inside
  CHECK_TRUE(idx.resolve(chain({"b"}), t_at(10001)).has_value());
}

TEST(shorter_digest_replaces_checkpoints) {
  // §6.3: re-index with a shorter digest REPLACES the chain (stale deeper
  // entries dropped, session re-pinned). §6.2's walk then finds the deepest
  // SURVIVING checkpoint: the shared c0 (partial-prefix reuse is still real —
  // §6.5's full miss is only for wholesale prefix change).
  AffinityIndex idx{AffinityIndex::Config{std::chrono::hours(1), 64}};
  const auto deep = chain({"c0", "c1", "c2", "c3"});
  idx.index("pA", deep, 1, t_at(10));
  CHECK_TRUE(idx.resolve(deep, t_at(11)).has_value());
  const auto shallow = chain({"c0"});
  idx.index("pA", shallow, 2, t_at(20));  // context loss / compaction
  // Re-pinned: surviving checkpoint c0 routes the deep query to backend 2.
  const auto via_c0 = idx.resolve(deep, t_at(21));
  REQUIRE(via_c0.has_value());
  CHECK_EQ(via_c0->backend, BackendId{2});
  CHECK_EQ(via_c0->session_id, std::string("pA"));
  // Proof the stale c3 entry is gone: bind pB at c3 alone. While pA held c3
  // (chain depth 4 each) the candidates would tie → nullopt. With pA's chain
  // now depth 1, c3 yields the lone candidate pB.
  idx.index("pB", chain({"c3"}), 5, t_at(22));
  const auto pinned = idx.resolve(deep, t_at(23));
  REQUIRE(pinned.has_value());
  CHECK_EQ(pinned->backend, BackendId{5});
  CHECK_EQ(idx.size(), size_t{2});
}

TEST(evict_backend_drops_everything_with_backend_down) {
  RecSink sink;
  std::vector<llmp::core::EvictNotice> notices;
  AffinityIndex idx{AffinityIndex::Config{std::chrono::hours(1), 64}, &sink,
                    [&](llmp::core::EvictNotice n) { notices.push_back(n); }};
  idx.index("pA", chain({"a"}), 7, t_at(10));
  idx.index("pB", chain({"b"}), 7, t_at(10));
  idx.index("pC", chain({"c"}), 8, t_at(10));
  idx.add_ref("pA");  // refs included — backend is unreachable, caches dead (§2)
  idx.evict_backend(7, t_at(20));
  CHECK_EQ(idx.size(), size_t{1});
  CHECK_EQ(notices.size(), size_t{2});
  for (const auto& n : notices) {
    CHECK_EQ(static_cast<int>(n.reason), static_cast<int>(EvictReason::BackendDown));
    CHECK_EQ(n.backend, BackendId{7});
  }
  CHECK_EQ(sink.count<status::EvSessionEvicted>(), size_t{2});
  if (const auto* e = sink.last<status::EvSessionEvicted>())
    CHECK_EQ(e->reason, std::string("backend_down"));
  CHECK_FALSE(idx.resolve(chain({"a"}), t_at(30)).has_value());
  CHECK_TRUE(idx.resolve(chain({"c"}), t_at(30)).has_value());  // other backend
}

TEST(sweep_clears_matching_backend_warm_holder_router_wiring) {
  // core.md §2: "clears that backend's warm_holder if it matches (done via a
  // callback the Router registers — core-internal wiring, no I/O)".
  Harness h(util::BoundFullPolicy::Wait, true, std::chrono::milliseconds(500));
  const TimePoint t0 = t_at(1000);
  std::vector<BackendId> only_t1{h.id("jaguar"), h.id("taddy-2")};
  auto v = h.router_->try_acquire(h.req("S", t0, nullptr, only_t1),
                                  llmp::util::indefinite(), {});
  std::optional<Lease> l = std::move(std::get<Lease>(v));  // on taddy-1
  const auto d = digest_of(chat_body("warm sweep"));
  h.bind("S", d, h.id("taddy-1"), t0);
  CHECK_EQ(h.warm("taddy-1"), std::string("S"));
  // S2 rides jaguar with NO digest → no affinity binding: its warm-holder has
  // nothing to evict and must survive any sweep untouched.
  auto v2 = h.router_->try_acquire(h.req("S2", t0), llmp::util::indefinite(), {});
  std::optional<Lease> l2 = std::move(std::get<Lease>(v2));
  CHECK_EQ(h.warm("jaguar"), std::string("S2"));

  h.aff_->sweep(t_at(2000));  // S's binding (last_seen 1000) TTLs out
  CHECK_FALSE(h.has_warm("taddy-1"));        // holder matched → cleared
  CHECK_EQ(h.warm("jaguar"), std::string("S2"));  // no binding → not cleared
  REQUIRE(h.notices.size() == 1);
  CHECK_EQ(h.notices[0].session_id, std::string("S"));
  CHECK_EQ(static_cast<int>(h.notices[0].reason), static_cast<int>(EvictReason::Ttl));

  // Holder-mismatch protection: S re-warms taddy-1 via release (§7.1 refresh);
  // a DIFFERENT session's binding dying on the same backend must not clear it.
  l.reset();  // Lease dtor → release: warm_holder(taddy-1) = "S" again
  CHECK_EQ(h.warm("taddy-1"), std::string("S"));
  const auto dGhost = digest_of(chat_body("ghost"));
  h.aff_->index("GHOST", dGhost, h.id("taddy-1"), t_at(2100));
  h.aff_->index("S", d, h.id("taddy-1"), t_at(2599));  // keep S inside TTL
  h.aff_->sweep(t_at(2600));  // GHOST hits its 500 ms lifetime → evicted
  CHECK_EQ(h.warm("taddy-1"), std::string("S"));  // holder ≠ GHOST → stays
  REQUIRE(h.notices.size() == 2);
  CHECK_EQ(h.notices[1].session_id, std::string("GHOST"));
  (void)l2;
}

TEST(bind_emits_evsession_bound_load_then_prefix) {
  RecSink sink;
  AffinityIndex idx{AffinityIndex::Config{std::chrono::hours(1), 64}, &sink};
  idx.index("pA", chain({"a"}), 1, t_at(10));
  if (const auto* b = sink.last<status::EvSessionBound>())
    CHECK_EQ(b->reason, std::string("load"));  // fresh binding
  else
    CHECK(false && "EvSessionBound on bind");
  idx.index("pA", chain({"a", "b"}), 2, t_at(20));
  if (const auto* b = sink.last<status::EvSessionBound>()) {
    CHECK_EQ(b->reason, std::string("prefix"));  // refresh (§2 reason mapping:
    CHECK_EQ(b->backend, std::string("2"));      //  frozen index() carries no
  }                                              //  reason — NOTE(M3))
  CHECK_EQ(sink.count<status::EvSessionBound>(), size_t{2});
}

TEST_MAIN()

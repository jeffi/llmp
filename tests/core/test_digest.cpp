// core.md §3 test_digest — checkpoint chain depths, block-boundary alignment,
// sampling-param stability (delegates the json module's canonicalizer —
// integration check), session id derivation. Pure logic; no router.
#include "core_test.hpp"

#include <llmp/core/digest.hpp>
#include <llmp/util/hash.hpp>

#include <algorithm>
#include <bit>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <span>
#include <string>
#include <unordered_set>

using namespace coretest;
using llmp::core::make_digest;
using llmp::core::PromptDigest;
using llmp::core::session_id_for_digest;

namespace {
// 700-byte user content ⇒ canonical length L (computed by the json module);
// checkpoints every `block` bytes, last checkpoint == full (§6.2).
std::string big_text(size_t n) {
  std::string s;
  s.reserve(n);
  for (size_t i = 0; i < n; ++i) s.push_back(static_cast<char>('a' + (i % 26)));
  return s;
}
}  // namespace

TEST(hit_bytes_for_translates_resolve_depth) {
  // M6d (llmp-spec §7.1 load tier): depth → shared-prefix BYTES. Chain
  // entries live at exact B_eff multiples with `full` last, so a partial hit
  // is depth·B_eff and a full-depth hit is the whole text.
  using llmp::core::hit_bytes_for;
  const auto d = digest_of(chat_body(big_text(3900)), /*block=*/1024);
  const size_t L = d.canonical.size();  // > 3900 (framing), < 4·1024
  REQUIRE(L > 3 * 1024);
  REQUIRE(L < 4 * 1024);
  CHECK_EQ(hit_bytes_for(d, 0, 1024), size_t{0});
  CHECK_EQ(hit_bytes_for(d, 1, 1024), size_t{1024});
  CHECK_EQ(hit_bytes_for(d, 3, 1024), size_t{3072});
  CHECK_EQ(hit_bytes_for(d, d.chain.size(), 1024), L);      // full hit
  CHECK_EQ(hit_bytes_for(d, d.chain.size() + 5, 1024), L);  // clamp
  // Clamped arithmetic on an over-deep (hand-made) chain: depth·B_eff may
  // never report more bytes than the text.
  PromptDigest over;
  over.canonical = std::string(100, 'x');
  over.chain.push_back(llmp::util::Hash2{});
  over.chain.push_back(llmp::util::Hash2{});
  CHECK_EQ(hit_bytes_for(over, 1, 1024), size_t{100});  // 1024 clamped to len
  // Empty canonical / zero depth ⇒ nothing cached, nothing to charge.
  PromptDigest empty;
  CHECK_EQ(hit_bytes_for(empty, 1, 1024), size_t{0});
}

TEST(chain_depth_matches_block_boundaries) {
  const auto body = chat_body(big_text(700));
  const auto d = digest_of(body, /*block=*/100);
  const size_t L = d.canonical.size();
  CHECK(L > 700);  // role/content framing adds bytes
  // chain[i] = H2(canonical[0..(i+1)*B]) for (i+1)*B < L, plus full at the end
  // (the recorded §6.2 reading: the last block boundary at/past the text IS
  // `full` — no duplicate checkpoint).
  size_t expected = 0;
  for (size_t end = 100; end < L; end += 100) ++expected;
  CHECK_EQ(d.depth(), expected + 1);  // +1 == the full-text checkpoint
  CHECK_EQ(d.chain.back(), d.full);
}

TEST(checkpoints_are_prefix_hashes_at_exact_boundaries) {
  const auto d = digest_of(chat_body(big_text(450)), 64);
  REQUIRE(d.depth() >= 2);
  for (size_t i = 0; i + 1 < d.chain.size(); ++i) {
    const auto bytes = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(d.canonical.data()),  // NOLINT
        (i + 1) * 64);
    CHECK_EQ(d.chain[i], llmp::util::hash2(bytes));  // §6.2 formula, verbatim
  }
  CHECK_EQ(d.chain.back(),
           llmp::util::hash2(std::span<const std::byte>(
               reinterpret_cast<const std::byte*>(d.canonical.data()),  // NOLINT
               d.canonical.size())));
}

TEST(shared_prefix_sessions_share_checkpoints_and_extend) {
  // Growth appends turns: the deeper digest keeps the shallower checkpoints.
  const auto short_body = body("{\"model\":\"m\",\"messages\":["
                               "{\"role\":\"system\",\"content\":\"" +
                               big_text(600) + "\"}]}");
  const auto long_body = body("{\"model\":\"m\",\"messages\":["
                              "{\"role\":\"system\",\"content\":\"" +
                              big_text(600) +
                              "\"},{\"role\":\"user\",\"content\":\"more\"}]}");
  const auto ds = digest_of(short_body, 64);
  const auto dl = digest_of(long_body, 64);
  CHECK_TRUE(dl.canonical.size() > ds.canonical.size());
  // Every SHARED boundary checkpoint (all full-text checkpoints of ds except
  // its terminal `full`, which the longer text passes) must be identical:
  size_t shared = 0;
  for (size_t i = 0; (i + 1) * 64 < ds.canonical.size(); ++i, ++shared)
    CHECK_EQ(dl.chain[i], ds.chain[i]);  // identical prefix ⇒ identical chain
  CHECK_TRUE(shared >= 9);               // 600+ bytes ⇒ deep chain for real
  CHECK_TRUE(dl.depth() > shared);       // the longer digest extends the chain
}

TEST(sampling_params_do_not_change_the_digest) {
  // Integration check with the json module (§6.1 volatile blacklist):
  // temperature/stream/max_tokens changes must NOT move the digest — neither
  // `full` nor any checkpoint.
  const auto base = digest_of(chat_body("hello world"), 16);
  const auto knobs = digest_of(
      body("{\"temperature\":0.9,\"stream\":true,\"max_tokens\":128,\"seed\":7,"
           "\"model\":\"m\",\"messages\":[{\"role\":\"user\",\"content\":"
           "\"hello world\"}]}"),
      16);
  CHECK_EQ(base.full, knobs.full);
  CHECK_EQ(base.depth(), knobs.depth());
  for (size_t i = 0; i < base.depth(); ++i) CHECK_EQ(base.chain[i], knobs.chain[i]);
  CHECK_EQ(base.canonical, knobs.canonical);
  // …while a CONTENT change does (§6.1 conservative rule):
  const auto changed = digest_of(chat_body("hello WORLD"), 16);
  CHECK_TRUE(!(base.full == changed.full));
}

TEST(session_id_is_p_plus_full_a_hex_and_stable) {
  const auto d = digest_of(chat_body("identity"), 16);
  const std::string id = session_id_for_digest(d);
  CHECK_EQ(id.size(), size_t{17});
  CHECK_EQ(id[0], 'p');
  for (size_t i = 1; i < id.size(); ++i)
    CHECK_TRUE(std::isxdigit(static_cast<unsigned char>(id[i])));
  CHECK_EQ(id, session_id_for_digest(d));  // stable
  // Manual construction pins the "p<hex(full.a)>" format (§6.4): lowercase
  // hex of the 8 big-endian-ish bytes of full.a.
  char buf[20];
  std::snprintf(buf, sizeof buf, "p%016llx",
                static_cast<unsigned long long>(d.full.a));
  CHECK_EQ(id, std::string(buf));
  // Different bodies → different ids:
  const auto d2 = digest_of(chat_body("other identity"), 16);
  CHECK_TRUE(session_id_for_digest(d2) != id);
}

TEST(invalid_bodies_produce_an_empty_digest) {
  // canonical_prompt nullopt paths (§6.1 digest-failure): make_digest yields
  // the empty digest — the PROXY maps nullopt → HTTP 400 before routing
  // (proxy.md §2); depth 0 resolves to nothing in the index.
  CHECK_EQ(make_digest(llmp::json::Value{}, 16).depth(), size_t{0});
  const auto arr = body("[1,2,3]");
  CHECK_EQ(make_digest(arr, 16).depth(), size_t{0});
  const auto no_msgs = body("{\"model\":\"m\"}");
  CHECK_EQ(make_digest(no_msgs, 16).depth(), size_t{0});
}

TEST(prefix_block_zero_degrades_to_single_full_checkpoint) {
  const auto d = digest_of(chat_body("zero block"), 0);
  CHECK_EQ(d.depth(), size_t{1});
  CHECK_EQ(d.chain[0], d.full);
}

// ---- large-prompt cost cap (decision #28, v0.1.1) --------------------------
// v0.1.0 re-hashed the WHOLE prefix per checkpoint (~n²/2B bytes): one
// ~150 KB agent prompt pinned a core for ~5 s (operator report 2026-11-06,
// stack sample in /tmp/llmp.sample.txt). The cap grows the block so the
// chain holds ≤ 64 entries. The formula below mirrors digest.cpp — together
// they pin it.

namespace {

size_t cap_block(size_t block, size_t len) {
  return std::max(block, std::bit_ceil((len + 63) / 64));
}

std::span<const std::byte> pre(const std::string& s, size_t end) {
  return {reinterpret_cast<const std::byte*>(s.data()), end};  // NOLINT
}

}  // namespace

TEST(adaptive_cap_inert_below_64kib_chain_byte_identical) {
  // Regression pin for every fixture/golden digest recorded at v0.1.0: for
  // canonical text ≤ 64 KiB the chain equals the naive full-prefix loop
  // exactly — values AND count.
  for (const size_t n : {size_t{700}, size_t{4096}, size_t{65000}}) {
    const auto d = digest_of(chat_body(big_text(n)), 1024);
    const size_t L = d.canonical.size();
    REQUIRE(L <= 65536);  // framing keeps these under the cap threshold
    REQUIRE(cap_block(1024, L) == 1024);
    size_t i = 0;
    for (size_t end = 1024; end < L; end += 1024, ++i)
      CHECK_EQ(d.chain[i], llmp::util::hash2(pre(d.canonical, end)));
    CHECK_EQ(i + 1, d.depth());  // +1 == terminal full checkpoint
    CHECK_EQ(d.chain.back(), d.full);
  }
}

TEST(large_canonical_adapts_block_with_exact_prefix_values) {
  const auto d = digest_of(chat_body(big_text(130000)), 1024);
  const size_t L = d.canonical.size();
  REQUIRE(L > 65536);
  const size_t block = cap_block(1024, L);  // 130 KB → 4096
  CHECK_TRUE(block > 1024);
  CHECK_TRUE(d.depth() <= size_t{64});  // ≤ 63 boundaries + full
  size_t i = 0;
  for (size_t end = block; end < L; end += block, ++i)
    CHECK_EQ(d.chain[i], llmp::util::hash2(pre(d.canonical, end)));  // exact
  CHECK_EQ(i + 1, d.depth());
  CHECK_EQ(d.chain.back(), d.full);
}

TEST(chains_across_sizes_intersect_at_shared_boundaries) {
  // Affinity depends on chains from differently sized requests sharing
  // VALUES. Power-of-two growth nests boundaries: every long-chain boundary
  // inside the short text appears verbatim in the short chain (B=1024 there,
  // B'=4096 here — same function, same prefixes).
  const std::string head = big_text(50000);
  const auto short_body = body("{\"model\":\"m\",\"messages\":["
                               "{\"role\":\"system\",\"content\":\"" + head +
                               "\"}]}");
  const auto long_body = body("{\"model\":\"m\",\"messages\":["
                              "{\"role\":\"system\",\"content\":\"" + head +
                              "\"},{\"role\":\"user\",\"content\":\"" +
                              big_text(80000) + "\"}]}");
  const auto ds = digest_of(short_body, 1024);   // ≈50 KiB → B stays 1024
  const auto dl = digest_of(long_body, 1024);    // ≈130 KiB → B' = 4096
  const size_t bl = cap_block(1024, dl.canonical.size());
  REQUIRE(bl > 1024);
  std::unordered_set<llmp::util::Hash2> shallow;  // std::hash<Hash2>, util.md §1
  for (const auto& h : ds.chain) shallow.insert(h);
  size_t checked = 0;
  for (size_t i = 0; i + 1 < dl.chain.size(); ++i) {  // exclude terminal full
    if ((i + 1) * bl >= ds.canonical.size()) break;   // beyond short text
    CHECK_TRUE(shallow.count(dl.chain[i]) == 1);
    ++checked;
  }
  CHECK_TRUE(checked >= 5);  // deep enough intersection to mean something
}

TEST(make_digest_1mb_prompt_within_time_bound) {
  // Scale guard: the old implementation needed minutes here; the capped one
  // is ~linear (≈32n bytes of hashing). Bound is loose on purpose — three
  // orders of magnitude above the fixed cost even under ASan.
  const auto huge = chat_body(big_text(1000000));
  const auto t0 = std::chrono::steady_clock::now();
  const auto d = digest_of(huge, 1024);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
  CHECK_TRUE(d.depth() > 1);
  CHECK_TRUE(d.depth() <= 64);
  // Raw-ms doctrine (00-infra §4): bound via test::latency slack. Calibrated
  // on this box: release ~15 ms, ASan/-O0 ~0.5 s, TSan ~5 s. The pre-fix
  // implementation took HOURS here under sanitizers — 30 s discriminates by
  // two+ orders of magnitude with sanitizer-safe margin.
  const auto budget = llmp::test::latency(30000);
  CHECK_TRUE(ms < budget.count());
}

TEST_MAIN()

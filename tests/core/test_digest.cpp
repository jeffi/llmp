// core.md §3 test_digest — checkpoint chain depths, block-boundary alignment,
// sampling-param stability (delegates the json module's canonicalizer —
// integration check), session id derivation. Pure logic; no router.
#include "core_test.hpp"

#include <llmp/core/digest.hpp>
#include <llmp/util/hash.hpp>

#include <cctype>
#include <cstdio>
#include <span>
#include <string>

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

TEST_MAIN()

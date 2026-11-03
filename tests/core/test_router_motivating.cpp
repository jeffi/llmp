// core.md §3 test_router_motivating — the FULL 8-step jaguar/taddy trace
// (llmp-spec §7.1) on the fake clock with manual lease hold/release. Every
// try_acquire returns an IMMEDIATE Lease — the trace never queues. Also pins
// the §7.1 "mechanism note" variant (D already finished → E gets jaguar).
#include "core_test.hpp"

#include <llmp/util/time.hpp>

#include <optional>
#include <string>
#include <variant>

using namespace coretest;
using llmp::util::indefinite;

namespace {
struct Step {
  const int64_t t_ms;
  const char* session;
  const char* want_backend;
};

// One acquired step: Lease held by the caller-visible optional.
void run_step(Harness& h, const PromptDigest& d, const Step& s,
              std::optional<Lease>& hold) {
  auto v = h.router_->try_acquire(h.req(s.session, t_at(s.t_ms), &d), indefinite(),
                                  {});
  auto* l = std::get_if<Lease>(&v);
  REQUIRE(l != nullptr);  // the trace NEVER queues (core.md §3)
  CHECK_EQ(l->backend(), h.id(s.want_backend));
  // Pipeline step 6 (llmp-spec §4.3): index at admit time.
  h.bind(s.session, d, l->backend(), t_at(s.t_ms));
  hold = std::move(*l);
}
}  // namespace

TEST(router_motivating_8_step_jaguar_taddy_trace) {
  Harness h;
  // Distinct fresh sessions A..E (distinct canonical texts).
  const auto dA = digest_of(chat_body("conversation A"));
  const auto dB = digest_of(chat_body("conversation B"));
  const auto dC = digest_of(chat_body("conversation C"));
  const auto dD = digest_of(chat_body("conversation D"));
  const auto dE = digest_of(chat_body("conversation E"));

  std::optional<Lease> lA, lB, lC, lD, lE;

  // 1 · A (new): jaguar 2.0 beats 1.0 → jaguar; warm_holder=A.
  run_step(h, dA, {1000, "A", "jaguar"}, lA);
  CHECK_EQ(h.warm("jaguar"), std::string("A"));
  CHECK_EQ(h.warm_since("jaguar"), t_at(1000));

  // 2 · B (new): jaguar 2.0/2=1.0 warm(A)→0.25; taddies 1.0; tie → fewer
  //     active (0) → equal last_used → lexicographic → taddy-1.
  run_step(h, dB, {2000, "B", "taddy-1"}, lB);
  CHECK_EQ(h.warm("taddy-1"), std::string("B"));

  // 3 · A finishes: release refreshes warm — holder A, window RESTARTS (§7.1).
  h.advance(t_at(3000));
  lA.reset();
  CHECK_EQ(h.warm("jaguar"), std::string("A"));
  CHECK_EQ(h.warm_since("jaguar"), t_at(3000));
  CHECK_EQ(h.active("jaguar"), 0);

  // 4 · C (new): jaguar idle but warm(A) 2.0×0.25=0.5; taddy-2 idle never-warm
  //     → 1.0 → taddy-2. (taddy-1 filtered: active==slots.)
  run_step(h, dC, {4000, "C", "taddy-2"}, lC);

  // 5 · D (new): taddies full (active==slots) → only jaguar remains → jaguar;
  //     warm_holder flips to D (A's slot-0 cache coexists at np=2).
  run_step(h, dD, {5000, "D", "jaguar"}, lD);
  CHECK_EQ(h.warm("jaguar"), std::string("D"));

  // 6 · B and C finish → warm: taddy-1=B, taddy-2=C (refreshed on release,
  //     windows restart at the release moment).
  h.advance(t_at(6000));
  lB.reset();
  lC.reset();
  CHECK_EQ(h.warm("taddy-1"), std::string("B"));
  CHECK_EQ(h.warm_since("taddy-1"), t_at(6000));
  CHECK_EQ(h.warm("taddy-2"), std::string("C"));
  CHECK_EQ(h.warm_since("taddy-2"), t_at(6000));

  // 7 · B returns: digest resolves to the live binding (within --session-ttl)
  //     → taddy-1, admitted immediately (its slot is free again).
  run_step(h, dB, {7000, "B", "taddy-1"}, lB);

  // 8 · E (new): jaguar active(D)=1 → 2.0/2=1.0, warm(D) → 0.25;
  //     taddy-1 full; taddy-2 active=0 warm(C, in window) → 0.25;
  //     tie 0.25 → FEWER ACTIVE (taddy-2: 0 < jaguar: 1) → taddy-2. ✓
  run_step(h, dE, {8000, "E", "taddy-2"}, lE);
}

TEST(router_motivating_mechanism_note_D_finished_gives_E_jaguar) {
  // §7.1 mechanism note: "if D had already finished, jaguar scores 2.0 vs
  // penalized-warm 0.25 and E gets jaguar". Here: jaguar idle, warm(D) →
  // 2.0 × 0.25 = 0.5; taddy-2 idle warm(C) → 1.0 × 0.25 = 0.25 → E → jaguar.
  // The narrative (test above) requires D in flight; core.md §3 says pin
  // BOTH variants.
  Harness h;
  const auto dA = digest_of(chat_body("conversation A"));
  const auto dB = digest_of(chat_body("conversation B"));
  const auto dC = digest_of(chat_body("conversation C"));
  const auto dD = digest_of(chat_body("conversation D"));
  const auto dE = digest_of(chat_body("conversation E"));
  std::optional<Lease> lA, lB, lC, lD, lE;

  run_step(h, dA, {1000, "A", "jaguar"}, lA);
  run_step(h, dB, {2000, "B", "taddy-1"}, lB);
  h.advance(t_at(3000));
  lA.reset();
  run_step(h, dC, {4000, "C", "taddy-2"}, lC);
  run_step(h, dD, {5000, "D", "jaguar"}, lD);
  h.advance(t_at(6000));
  lB.reset();
  lC.reset();
  h.advance(t_at(6500));
  lD.reset();  // ← the variant: D finishes before E arrives
  run_step(h, dE, {8000, "E", "jaguar"}, lE);
}

TEST_MAIN()

#pragma once
// Shared helpers for tests/core (testkit extension, NOT a test itself).
// FAKE CLOCK ONLY (core.md §3): TimePoints are built from explicit ms offsets;
// no real time, no threads in any shared-kernel test. The motivating harness
// is the llmp-spec §7.1 jaguar/taddy topology: jaguar speed 2.0 / slots 2,
// taddy-1 and taddy-2 speed 1.0 / slots 1, pinned Options defaults otherwise.
#include <llmp/core/affinity.hpp>
#include <llmp/core/backend.hpp>
#include <llmp/core/digest.hpp>
#include <llmp/core/policy.hpp>
#include <llmp/core/router.hpp>
#include <llmp/json/json.hpp>
#include <llmp/status/events.hpp>
#include <llmp/test/test.hpp>
#include <llmp/util/options.hpp>
#include <llmp/util/time.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace coretest {

namespace json = llmp::json;  // short aliases matching module-internal style
namespace status = llmp::status;
namespace util = llmp::util;

using llmp::core::AffinityIndex;
using llmp::core::Backend;
using llmp::core::BackendId;
using llmp::core::BackendRegistry;
using llmp::core::HealthState;
using llmp::core::Lease;
using llmp::core::PromptDigest;
using llmp::core::Reject;
using llmp::core::RouteRequest;
using llmp::core::Router;
using llmp::core::StaticWeightPolicy;
using llmp::core::TicketId;
using llmp::util::Duration;
using llmp::util::Options;
using llmp::util::TimePoint;

// ---- fake clock: advance only when told (core.md §3) -------------------------
inline TimePoint t_at(int64_t ms) { return TimePoint(Duration(ms)); }

// ---- recording status sink (event goldens; emitted under L3 = test thread) --
class RecSink : public llmp::status::StatusSink {
 public:
  void emit(const llmp::status::StatusEvent& e) override { evs.push_back(e); }
  void clear() { evs.clear(); }
  template <class E>
  size_t count() const {
    size_t n = 0;
    for (const auto& e : evs)
      if (std::holds_alternative<E>(e)) ++n;
    return n;
  }
  template <class E>
  const E* last() const {
    for (size_t i = evs.size(); i-- > 0;)
      if (const auto* p = std::get_if<E>(&evs[i])) return p;
    return nullptr;
  }
  template <class E>
  std::vector<const E*> all_of() const {
    std::vector<const E*> out;
    for (const auto& e : evs)
      if (const auto* p = std::get_if<E>(&e)) out.push_back(p);
    return out;
  }
  std::vector<llmp::status::StatusEvent> evs;
};

// ---- digest builders (json::parse + make_digest; §6.1 canonical via json) ---
inline json::Value body(std::string text) {
  auto r = llmp::json::parse(text);
  REQUIRE(std::holds_alternative<llmp::json::Value>(r));
  return std::get<llmp::json::Value>(r);
}

inline PromptDigest digest_of(const json::Value& v, size_t block = 1024) {
  return llmp::core::make_digest(v, block);
}

// Fresh distinct session body ("turn <n>" gives a distinct digest per n).
inline json::Value chat_body(std::string_view text, std::string_view extra = {}) {
  std::string s = "{\"model\":\"m\",\"messages\":[{\"role\":\"user\",\"content\":\"";
  s += text;
  s += "\"";
  s += extra;
  s += "}]}";
  return body(s);
}

// ---- call recorder: AdmitFn outcomes in fire order ---------------------------
struct CallLog {
  struct Entry {
    TicketId ticket = 0;  // resolved ticket this callback belongs to
    bool admitted = false;
    BackendId backend = 0;
    Reject why = Reject::QueueTimeout;
    std::optional<Lease> held;  // admitted Leases are RETAINED: letting the
  };                            // callback's variant die would release the
  std::vector<Entry> entries;   // slot and cascade the next admission
  size_t count() const { return entries.size(); }
  const Entry* at(size_t i) const { return i < entries.size() ? &entries[i] : nullptr; }
};

// ---- the §7.1 harness --------------------------------------------------------
// jaguar (speed 2.0, slots 2) @ ids[0], taddy-1 / taddy-2 (speed 1.0, slots 1).
class Harness {
 public:
  explicit Harness(util::BoundFullPolicy policy = util::BoundFullPolicy::Wait,
                   bool probe = true, util::Duration ttl = util::Duration{-1}) {
    opts_.backends = {
        {"jaguar", "127.0.0.1", 18001, 2, 2.0, "", ""},
        {"taddy-1", "127.0.0.1", 18002, 1, 1.0, "", ""},
        {"taddy-2", "127.0.0.1", 18003, 1, 1.0, "", ""},
    };
    opts_.bound_full_policy = policy;
    // AffinityIndex copies Config at construction; overriding opts_ later
    // has no effect — TTL must be set here, before aff_.emplace().
    if (ttl.count() >= 0) opts_.session_ttl = ttl;
    reg_.emplace(opts_);
    aff_.emplace(AffinityIndex::Config{opts_.session_ttl, opts_.max_bindings},
                 &sink_,
                 [this](llmp::core::EvictNotice n) { notices.push_back(n); });
    pol_.emplace(*aff_, opts_);
    // Router first-declared-last so it dies FIRST (members destruct in reverse
    // declaration order; Router references the others).
    router_.emplace(*reg_, *aff_, *pol_, opts_, &sink_, nullptr);
    if (probe) healthy();  // probes at startup (llmp-spec §7.4): all come up
  }

  // Mark all backends healthy at `t` (default t0). Fresh registry starts
  // Unknown — tests route only after this, mirroring the startup probe.
  void healthy(TimePoint t = t_at(0)) {
    for (Backend* b : reg_->all()) router_->on_health(b->id, true, "probe ok", t);
  }

  // Advance the kernel's injected clock (the Lease-dtor seam, router.hpp
  // NOTE(M3)): re-affirming health of an already-healthy backend is a no-op
  // statewise (no events), but it carries `now` into the kernel.
  void advance(TimePoint t) { router_->on_health(1, true, "clock", t); }

  BackendId id(std::string_view name) {
    Backend* b = reg_->by_name(name);
    REQUIRE(b != nullptr);
    return b->id;
  }
  Backend* backend(std::string_view name) { return reg_->by_name(name); }
  int active(std::string_view name) { return reg_->by_name(name)->active; }
  bool has_warm(std::string_view name) {
    return reg_->by_name(name)->warm_holder.has_value();
  }
  std::string warm(std::string_view name) {
    return reg_->by_name(name)->warm_holder.value_or(std::string{});
  }
  TimePoint warm_since(std::string_view name) {
    return reg_->by_name(name)->warm_since;
  }

  RouteRequest req(std::string_view session, TimePoint now,
                   const PromptDigest* d = nullptr,
                   std::vector<BackendId> exclude = {}) {
    return RouteRequest{llmp::core::SessionKey{std::string(session)}, d, "m", now,
                        std::move(exclude)};
  }

  // try_acquire without queueing intent (done records into log if queued).
  std::variant<Lease, TicketId, Reject> acquire(const RouteRequest& r,
                                                Duration timeout, TicketId* out_id,
                                                CallLog* log) {
    auto res = router_->try_acquire(r, timeout, [log, out_id](
                                                   std::variant<Lease, Reject> oc) {
      if (!log) return;
      CallLog::Entry e;
      e.ticket = out_id ? *out_id : 0;
      if (auto* l = std::get_if<Lease>(&oc)) {
        e.admitted = true;
        e.backend = l->backend();
        e.held = std::move(*l);  // keep the slot occupied (see Entry::held)
      } else {
        e.why = std::get<Reject>(oc);
      }
      log->entries.push_back(std::move(e));  // Entry is move-only (optional<Lease>)
    });
    if (auto* t = std::get_if<TicketId>(&res))
      if (out_id) *out_id = *t;
    return res;
  }

  // Queue a bound-or-not waiter with a bare done-counter (no CallLog entry).
  TicketId queue(const RouteRequest& r, Duration timeout = llmp::util::indefinite()) {
    auto res = router_->try_acquire(r, timeout, [](std::variant<Lease, Reject>) {});
    auto* t = std::get_if<TicketId>(&res);
    REQUIRE(t != nullptr);
    return *t;
  }

  // Queue a waiter with an explicit callback (returns the fresh TicketId).
  TicketId queue_with(const RouteRequest& r, Duration timeout,
                      std::function<void(std::variant<Lease, Reject>)> done) {
    auto res = router_->try_acquire(r, timeout, std::move(done));
    auto* t = std::get_if<TicketId>(&res);
    REQUIRE(t != nullptr);
    return *t;
  }

  // Index a binding the way the pipeline does at admit (llmp-spec §4.3 step 6).
  void bind(std::string_view session, const PromptDigest& d, BackendId b,
            TimePoint now) {
    aff_->index(session, d, b, now);
  }

  // Members are constructed in this order; Router (last) is destroyed first.
  Options opts_;
  RecSink sink_;
  std::optional<BackendRegistry> reg_;
  std::optional<AffinityIndex> aff_;
  std::optional<StaticWeightPolicy> pol_;
  std::optional<Router> router_;
  std::vector<llmp::core::EvictNotice> notices;
};

}  // namespace coretest

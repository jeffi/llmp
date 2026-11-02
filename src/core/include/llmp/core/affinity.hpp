#pragma once
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <llmp/core/backend.hpp>
#include <llmp/core/digest.hpp>
#include <llmp/status/events.hpp>
#include <llmp/util/time.hpp>

namespace llmp::core {

struct Binding { std::string session_id; BackendId backend;
                 util::Hash2 digest_full; std::vector<util::Hash2> chain;
                 util::TimePoint last_seen; int refs = 0; };
enum class EvictReason { Ttl, Lru, BackendDown };
struct EvictNotice { std::string session_id; BackendId backend; EvictReason reason; };
using EvictSink = std::function<void(EvictNotice)>;
// Non-blocking contract (llmp-spec §5.5 C10): the app-injected sink pushes to
// its own bounded queue; AffinityIndex may call it while holding its lock.

class AffinityIndex {               // one lock inside (documented)
 public:
  struct Config { util::Duration session_ttl; size_t max_bindings; };
  explicit AffinityIndex(Config, status::StatusSink* = nullptr,
                         EvictSink = {});   // emits EvSessionBound/EvSessionEvicted;
                                            // delivers every notice via EvictSink
  void index(std::string_view session_id, const PromptDigest&, BackendId,
             util::TimePoint now);            // bind or refresh deepest checkpoint
  struct Hit { BackendId backend; std::string session_id; };
  std::optional<Hit> resolve(const PromptDigest&, util::TimePoint now);
      // deepest-hit rule + ambiguity resolution (llmp-spec §6.2)
  void touch(std::string_view session_id, util::TimePoint);
  void add_ref(std::string_view session_id);
  void drop_ref(std::string_view session_id);
  void sweep(util::TimePoint now);            // TTL + LRU cap → EvictSink
  void evict_backend(BackendId, util::TimePoint);
      // reason BackendDown; called by Router on Healthy→Unhealthy (cache is gone);
      // notices go to the same EvictSink — nothing is lost regardless of caller
  size_t size() const { return bindings_.size(); }
  // for /stats:
  template <class Fn> void for_each(Fn&&) const;   // fn(const Binding&)

 private:
  // NOTE(m0): Config/sink/evict-sink storage lands with the real impl (inert
  // stub fields would trip -Wunused-private-field); bindings_ backs size()
  // and for_each below.
  std::vector<Binding> bindings_;   // M0 placeholder container
};

template <class Fn>
void AffinityIndex::for_each(Fn&& fn) const {
  for (const Binding& b : bindings_) fn(b);
}

}  // namespace llmp::core

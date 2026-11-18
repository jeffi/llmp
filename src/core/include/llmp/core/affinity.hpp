#pragma once
#include <cstddef>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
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
  struct Hit { BackendId backend; std::string session_id;
               size_t depth = 0; };  // leading checkpoints of the QUERIED
                                      // digest that match (M6d hit_bytes_for)
  std::optional<Hit> resolve(const PromptDigest&, util::TimePoint now);
      // deepest-hit rule + ambiguity resolution (llmp-spec §6.2)
  void touch(std::string_view session_id, util::TimePoint);
  void add_ref(std::string_view session_id);
  void drop_ref(std::string_view session_id);
  void sweep(util::TimePoint now);            // TTL + LRU cap → EvictSink
  void evict_backend(BackendId, util::TimePoint);
      // reason BackendDown; called by Router on Healthy→Unhealthy (cache is gone);
      // notices go to the same EvictSink — nothing is lost regardless of caller
  size_t size() const {
    // const READERS take the same leaf lock as every writer (M6e-era TSan:
    // the /stats gauge raced unsynchronized with index()/sweep() writes —
    // exactly the race the banner lines in test_console_output witnessed).
    std::lock_guard<std::mutex> g(mtx_);
    return bindings_.size();
  }
  // for /stats:
  template <class Fn> void for_each(Fn&&) const;   // fn(const Binding&)

 private:
  // NOTE(M3): PRIVATE helpers + storage only — frozen public surface
  // unchanged. `mtx_` is the header's documented "one lock inside": Router
  // calls nest it INSIDE Router::mtx_ (L3 → index lock, acyclic — the index
  // never calls into Router while holding it; llmp-spec §4.4 names L3→{L4,L6}
  // as legal nesting, and index→L4/L6 mirrors that as a leaf-relative order).
  // Every PUBLIC method — const readers included — holds it; nothing reads
  // the storage unlocked (mutable only so `size()`/`for_each()` can).
  friend class Router;  // core-internal wiring only (no public surface)
  using WarmClearFn = std::function<void(std::string_view session_id, BackendId)>;
  using NameFn = std::function<std::string(BackendId)>;
  void set_warm_clear(WarmClearFn fn) { warm_clear_ = std::move(fn); }
  void set_name_fn(NameFn fn) { name_ = std::move(fn); }

  struct HashLess {  // ordered-container key for determinism (core.md §2)
    bool operator()(const util::Hash2& x, const util::Hash2& y) const {
      return x.a != y.a ? x.a < y.a : x.b < y.b;
    }
  };
  Binding* find_mut(std::string_view session_id);
  const Binding* find(std::string_view session_id) const;
  void drop_checkpoints(const Binding& b);
  void add_checkpoints(const Binding& b);
  std::string name_of(BackendId id) const;
  void remove_locked(std::vector<Binding>::iterator it);

  mutable std::mutex mtx_;
  Config cfg_;
  status::StatusSink* sink_ = nullptr;
  EvictSink evict_;
  WarmClearFn warm_clear_;
  NameFn name_;
  std::vector<Binding> bindings_;   // backs size() and for_each below
  std::map<std::string, size_t> by_session_;                 // session → slot
  std::map<util::Hash2, std::vector<std::string>, HashLess> checkpoints_;
};

template <class Fn>
void AffinityIndex::for_each(Fn&& fn) const {
  std::lock_guard<std::mutex> g(mtx_);  // fn runs UNDER the lock: it must
  for (const Binding& b : bindings_) fn(b);  // not call back into the index
}

}  // namespace llmp::core

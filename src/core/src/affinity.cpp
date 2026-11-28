// AffinityIndex — llmp-spec §6.2/§6.3, core.md §2. Locking: `mtx_` is the
// index's own documented single lock (affinity.hpp NOTE(M3)); Router nests it
// inside L3. sweep() delivers notices AFTER releasing the index lock so the
// Router-registered warm-clear callback (which takes L3) can never invert the
// L3 → index order (llmp-spec §4.4). No I/O, no clock reads: `now` injected.
#include <llmp/core/affinity.hpp>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace llmp::core {

AffinityIndex::AffinityIndex(Config cfg, status::StatusSink* sink, EvictSink evict)
    : cfg_(cfg), sink_(sink), evict_(std::move(evict)) {}

std::string AffinityIndex::name_of(BackendId id) const {
  if (name_) return name_(id);
  return std::to_string(id);  // standalone default (no Router wiring)
}

Binding* AffinityIndex::find_mut(std::string_view session_id) {
  auto it = by_session_.find(std::string(session_id));
  if (it == by_session_.end()) return nullptr;
  return &bindings_[it->second];
}

const Binding* AffinityIndex::find(std::string_view session_id) const {
  auto it = by_session_.find(std::string(session_id));
  if (it == by_session_.end()) return nullptr;
  return &bindings_[it->second];
}

void AffinityIndex::add_checkpoints(const Binding& b) {
  for (const util::Hash2& h : b.chain) checkpoints_[h].push_back(b.session_id);
}

void AffinityIndex::drop_checkpoints(const Binding& b) {
  for (const util::Hash2& h : b.chain) {
    auto it = checkpoints_.find(h);
    if (it == checkpoints_.end()) continue;
    auto& v = it->second;
    v.erase(std::remove(v.begin(), v.end(), b.session_id), v.end());
    if (v.empty()) checkpoints_.erase(it);
  }
}

void AffinityIndex::remove_locked(std::vector<Binding>::iterator it) {
  drop_checkpoints(*it);
  // swap-remove keeps bindings_ compact; iteration order only feeds /stats
  // display (never decisions — determinism rule, core.md §2). The element
  // moved into `it`'s slot must be re-registered BEFORE pop_back(): reading
  // bindings_.back() after an iter_swap() would name the VICTIM (it landed in
  // the last slot), leaving the mover's by_session_ index stale.
  const std::string victim = it->session_id;
  const size_t pos = static_cast<size_t>(it - bindings_.begin());
  if (pos != bindings_.size() - 1) {
    *it = std::move(bindings_.back());
    by_session_[it->session_id] = pos;
  }
  bindings_.pop_back();
  by_session_.erase(victim);
}

// Bind or refresh. §6.3: re-indexing with a shorter/different-prefix digest
// REPLACES the session's checkpoint chain (stale deeper entries dropped).
// EvSessionBound reason: "load" for a fresh binding, "prefix" for a refresh
// (the frozen index() signature carries no reason; recorded interpretation).
void AffinityIndex::index(std::string_view session_id, const PromptDigest& d,
                          BackendId backend, util::TimePoint now) {
  std::lock_guard<std::mutex> g(mtx_);
  if (Binding* b = find_mut(session_id)) {
    drop_checkpoints(*b);
    b->backend = backend;
    b->digest_full = d.full;
    b->chain = d.chain;
    b->last_seen = now;
    add_checkpoints(*b);
    if (sink_)
      sink_->emit(status::EvSessionBound{b->session_id, name_of(backend), "prefix"});
    return;
  }
  Binding b;
  b.session_id = std::string(session_id);
  b.backend = backend;
  b.digest_full = d.full;
  b.chain = d.chain;
  b.last_seen = now;
  bindings_.push_back(std::move(b));
  by_session_[bindings_.back().session_id] = bindings_.size() - 1;
  add_checkpoints(bindings_.back());
  if (sink_)
    sink_->emit(status::EvSessionBound{std::string(session_id), name_of(backend),
                                       "load"});
}

// §6.2: walk the query chain deepest→shallowest; the FIRST checkpoint present
// yields the candidate set. Single candidate → hit. Multiple sessions share a
// checkpoint → prefer the deepest OWN chain; still tied → nullopt (unbound,
// load placement; the request binds fresh at its own full depth). resolve is
// a pure query: last_seen refresh happens at admit via index() and at finish
// via touch() (§6.3 "on hit AND on finish" = admit AND finish), never here.
std::optional<AffinityIndex::Hit> AffinityIndex::resolve(const PromptDigest& d,
                                                         util::TimePoint /*now*/) {
  std::lock_guard<std::mutex> g(mtx_);
  for (size_t i = d.chain.size(); i-- > 0;) {
    auto it = checkpoints_.find(d.chain[i]);
    if (it == checkpoints_.end() || it->second.empty()) continue;
    const Binding* best = nullptr;
    bool tied = false;
    for (const std::string& sid : it->second) {
      const Binding* b = find(sid);
      if (!b) continue;  // stale checkpoint entry (defensive; shouldn't occur)
      if (!best) { best = b; continue; }
      if (b->chain.size() > best->chain.size()) { best = b; tied = false; }
      else if (b->chain.size() == best->chain.size()) tied = true;
    }
    if (!best) continue;
    if (tied) return std::nullopt;  // still-tied candidates → unbound
    // depth = leading checkpoints of the QUERIED digest that match: chain
    // values are exact prefix hashes at nested boundaries, so a value found
    // at index i implies every leading index < i matches too (M6d §15).
    return Hit{best->backend, best->session_id, i + 1};
  }
  return std::nullopt;
}

void AffinityIndex::touch(std::string_view session_id, util::TimePoint now) {
  std::lock_guard<std::mutex> g(mtx_);
  if (Binding* b = find_mut(session_id)) b->last_seen = now;
}

void AffinityIndex::add_ref(std::string_view session_id) {
  std::lock_guard<std::mutex> g(mtx_);
  if (Binding* b = find_mut(session_id)) b->refs += 1;
}

void AffinityIndex::drop_ref(std::string_view session_id) {
  std::lock_guard<std::mutex> g(mtx_);
  if (Binding* b = find_mut(session_id)) b->refs = b->refs > 0 ? b->refs - 1 : 0;
}

namespace {
struct Eviction {
  std::string session;
  BackendId backend;
  EvictReason reason;
};
}  // namespace

// TTL first (all expired), then LRU while size() > max_bindings; bindings with
// refs > 0 are skipped (they sweep next tick). "Expired at TTL" boundary is
// `now - last_seen >= session_ttl` (session_ttl is the lifetime without a
// hit, llmp-spec §5.1 — a binding dies AT its lifetime; pinned in
// test_affinity::ttl_evicts_at_exact_lifetime). LRU tie → lexicographic
// session id (determinism). Events + EvictSink + Router warm-clear all fire
// AFTER the index lock drops (warm-clear takes L3 — order must not invert).
void AffinityIndex::sweep(util::TimePoint now) {
  std::vector<Eviction> evicted;
  {
    std::lock_guard<std::mutex> g(mtx_);
    for (size_t i = 0; i < bindings_.size();) {
      const Binding& b = bindings_[i];
      if (b.refs == 0 && now - b.last_seen >= cfg_.session_ttl) {
        evicted.push_back({b.session_id, b.backend, EvictReason::Ttl});
        remove_locked(bindings_.begin() + static_cast<std::ptrdiff_t>(i));
        continue;  // element swapped in at i — re-examine
      }
      ++i;
    }
    while (bindings_.size() > cfg_.max_bindings) {
      auto victim = bindings_.end();
      for (auto it = bindings_.begin(); it != bindings_.end(); ++it) {
        if (it->refs != 0) continue;
        if (victim == bindings_.end() || it->last_seen < victim->last_seen ||
            (it->last_seen == victim->last_seen && it->session_id < victim->session_id))
          victim = it;
      }
      if (victim == bindings_.end()) break;  // all pinned by refs
      evicted.push_back({victim->session_id, victim->backend, EvictReason::Lru});
      remove_locked(victim);
    }
  }
  for (const Eviction& e : evicted) {
    if (sink_)
      sink_->emit(status::EvSessionEvicted{
          e.session, name_of(e.backend),
          e.reason == EvictReason::Ttl ? "ttl" : "lru"});
    if (evict_) evict_(EvictNotice{e.session, e.backend, e.reason});
    if (warm_clear_) warm_clear_(e.session, e.backend);
  }
}

// Healthy→Unhealthy (called by Router under L3): the KV caches died with the
// backend, so EVERY binding on it drops immediately — refs included (in-flight
// leases end on their own via upstream failure, core.md §2). Emits
// EvSessionEvicted(backend_down) per binding and delivers BackendDown notices
// to the same EvictSink. warm_holder is cleared by the Router itself (it owns
// Backend state), so no warm-clear callback here.
void AffinityIndex::evict_backend(BackendId backend, util::TimePoint /*now*/) {
  std::lock_guard<std::mutex> g(mtx_);
  for (size_t i = 0; i < bindings_.size();) {
    const Binding& b = bindings_[i];
    if (b.backend != backend) { ++i; continue; }
    const std::string session = b.session_id;
    remove_locked(bindings_.begin() + static_cast<std::ptrdiff_t>(i));
    if (sink_)
      sink_->emit(status::EvSessionEvicted{session, name_of(backend),
                                           "backend_down"});
    if (evict_) evict_(EvictNotice{session, backend, EvictReason::BackendDown});
  }
}

}  // namespace llmp::core

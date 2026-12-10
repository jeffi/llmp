#pragma once
// The backend's own identity card (llmp-spec §5.3 `props`, v0.4).
//
// GET /props is the one endpoint that says what a backend IS rather than what
// it is doing: its build (`build_info`), the model it serves (`model_alias`),
// and — the fact llmp cannot read anywhere else — how many slots the backend
// was actually started with (`total_slots`). The second half matters because
// every busy-bar denominator on the dashboard follows the CONFIG number
// (`slots=N`); when the live config and the live process disagree, the only
// witness is this endpoint, and the disagreement is exactly the class of
// operator error the fleet actually has (a config copied from an older setup).
//
// /props is NOT a llama.cpp-standard shape: the live fleet answers it from a
// rewritten wrapper (measured 2026-12-08: `Strata 0.1.57`/`0.1.69`, ~11 KB of
// which 94% is `chat_template`). So the read is tolerant (absent fields stay
// absent, never invented), the endpoint is feature-detected (a 404/501 latches
// "unsupported", the same honesty ladder as /slots), and `chat_template` is
// dropped AT THE PARSE BOUNDARY — ten kilobytes of prompt grammar per backend
// is the decoration this project does not put in its documents.
//
// Cadence is the other difference from /slots: props are STATIC in anything
// llmp reads, so this is fetched ONCE when a backend is first seen healthy and
// again on each down→up transition (a restart can change every field). There
// is no props poll loop, and the cost model of a steady poll (~1 MB/day of
// identity facts nobody needs twice) is the reason.
//
// Concurrency mirrors SlotsCache: ONE mutex, a LEAF — nothing is called and no
// other lock is acquired while it is held (copy in, copy out). The health
// poller thread writes; any thread serving /stats or a stream tick reads
// through the C18 gauge pull, outside L4.
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

#include <llmp/util/time.hpp>

namespace llmp::llamacpp {

// What the backend said it is, minus the chat template. Every field is
// whatever /props reported, with the numeric -1 sentinel for "not said"
// (same convention as SlotSnap's n_cache: unreported is never zero).
struct Props {
  std::string build_info;   // e.g. "Strata 0.1.69" — what we are talking to
  std::string model_alias;  // the served id, straight from the backend
  int64_t total_slots = -1;  // slots the PROCESS was started with; -1 = not
                             // reported (stock llama.cpp does not report it)
  int64_t n_ctx = -1;        // default_generation_settings.n_ctx (capacity)
  bool vision = false;       // modalities.vision
  bool sleeping = false;     // is_sleeping (a parked model answers slowly)

  // True when the read produced at least one fact worth rendering. An all-
  // default Props is "nothing was said", which the panel states as such
  // instead of printing an empty fingerprint.
  bool present() const {
    return !build_info.empty() || !model_alias.empty() || total_slots >= 0 ||
           n_ctx >= 0 || vision || sleeping;
  }
};

class PropsCache {
 public:
  // Why there is no fingerprint on screen yet. The vocabulary deliberately
  // drops SlotsCache's "off" — there is no props flag to be off, the read is
  // unconditional — and keeps every other word identical so the page can
  // explain both panels the same way.
  enum class State {
    Ok,            // props below came from a completed read
    Unsupported,   // answered 404/501 — this server has no /props (stock)
    Unavailable,   // reachable endpoint, failed read (down, timeout, garbage)
    Pending,       // backend is healthy, the first fetch has not completed
  };

  struct Entry {
    State state = State::Pending;
    util::TimePoint at{};  // when `props` were read (steady_clock; 0 = never)
    std::string note;      // failure detail for the panel; "" when Ok
    Props props;           // the LAST good read (a Failed poll keeps it, same
                           // rule as SlotsCache: stale beats memory-holed)
  };

  void put(const std::string& backend, Entry e) {
    std::lock_guard<std::mutex> g(mtx_);
    entries_[backend] = std::move(e);
  }

  // Copy-out: the reader formats a document from this, so it must not be able
  // to observe the poller's next write halfway through.
  Entry get(const std::string& backend) const {
    std::lock_guard<std::mutex> g(mtx_);
    const auto it = entries_.find(backend);
    return it == entries_.end() ? Entry{} : it->second;
  }

 private:
  mutable std::mutex mtx_;  // leaf
  std::map<std::string, Entry> entries_;
};

}  // namespace llmp::llamacpp

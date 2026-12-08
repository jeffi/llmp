#pragma once
// The per-slot KV cache view (llmp-spec §5.3 `slots_detail`, v0.3).
//
// llama-server's GET /slots is the only place that knows what each KV slot is
// actually holding — how much context is resident, whether the slot is mid
// generation, whether its cache is warm. That is exactly the picture an operator
// wants next to "3/8 busy", and exactly the picture llmp cannot derive from its
// own counters (a lease says a slot is taken; it does not say the backend has
// 40 000 tokens of someone's session sitting in it).
//
// So it is POLLED, and a poll is not a fact about now — it is a fact about when
// it ran. This type is where that difference is made impossible to ignore: every
// entry carries the instant it was read and whether it is usable at all, and the
// reader never sees a half-updated vector because the poller wrote it while a
// /stats request was formatting one.
//
// Concurrency: ONE mutex, and it is a LEAF — nothing is called and no other lock
// is acquired while it is held (copy in, copy out). The poller thread writes; any
// thread serving /stats or a stream tick reads through the C18 gauge pull, which
// runs outside L4. That keeps a slow or wedged backend out of the read path
// entirely: the reader gets the last completed poll plus its age, never a
// blocking fetch.
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <llmp/util/time.hpp>

namespace llmp::llamacpp {

class SlotsCache {
 public:
  // One KV slot as llama-server reported it. Absent optionals keep the numeric
  // sentinel from Adapter (-1 = the backend did not say).
  struct Slot {
    int64_t id = -1;
    std::string state;   // "idle" | "processing" | backend-specific
    bool prefill_only = false;  // state came from is_processing: true means
                                // "prefilling", false means "not prefilling"
                                // (decoding reads as idle) — see adapter.cpp
    int64_t n_ctx = 0;   // slot capacity in tokens
    int64_t n_prompt = 0;
    int64_t n_cache = 0;  // -1 = not reported
    int64_t n_predict = 0;
    bool cache_prompt = false;
  };

  // Why a backend's slot detail is not on screen. Rendered verbatim into
  // /stats `slots_state`, so the page explains itself instead of showing an
  // empty panel the operator has to guess about.
  enum class State {
    Ok,            // fresh rows below
    Off,           // --no-ui-slots: never polled, nothing to explain
    Unsupported,   // answered 501 — this llama-server has no slot endpoint
    Unavailable,   // reachable endpoint, failed read (down, timeout, garbage)
    Pending,       // polling is on, no poll completed yet (the first seconds)
  };

  struct Entry {
    State state = State::Pending;
    util::TimePoint at{};   // when `rows` were read (steady_clock; 0 = never)
    std::string note;       // failure detail for the panel; "" when Ok
    std::vector<Slot> rows;
  };

  void put(const std::string& backend, Entry e) {
    std::lock_guard<std::mutex> g(mtx_);
    entries_[backend] = std::move(e);
  }

  // Copy-out: the reader formats a document from this, so it must not be able to
  // observe the poller's next write halfway through.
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

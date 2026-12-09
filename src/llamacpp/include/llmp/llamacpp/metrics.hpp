#pragma once
// The backend's own scoreboard (llmp-spec §5.3 `metrics`, v0.4).
//
// GET /metrics on the live fleet answers a Strata-specific ~15 KB JSON blob
// (measured 2026-12-08: NOT Prometheus text; a Prometheus-speaking stock
// llama.cpp answers text/plain, which this reader treats as "wrong document
// for this reader" and latches). Of those 15 KB, ~1.8 KB carries facts llmp
// cannot get anywhere else, and they fall in three groups:
//
//   live    — instantaneous, BACKEND granularity: `state` ("generating" while
//             every /slots vocabulary in the fleet says "idle" — the liveness
//             truth the slot word cannot give), `running`, and the queue
//             depths (queued/waiting/admitting/outside_slots).
//   totals  — monotonic since the backend started: requests, prompt_tokens,
//             reused (the BACKEND's KV reuse — a different quantity than
//             llmp's per-request `cache_hit`, and the panel must never blur
//             them), output_tokens, prompt_ms, decode_ms.
//   conv_*  — the backend's conversation cache: parks/restores/evictions and
//             the bytes/budget behind them.
//
// Everything else is dropped AT THE PARSE BOUNDARY, by measurement rather
// than taste: `requests[]` (a 12-row ring, 6.3 KB) and `history` (60-sample
// sparklines, 4.8 KB) are 73% of the body and churn on every poll — response
// level caching is useless, parsed-field diffing is what survives; `hardware`
// is a different panel's question; and `live.slots[].state` is the SAME blind
// "idle" word /slots was measured to give mid-decode — building a per-slot
// heatmap on it would launder a known-lie into a picture. llmp reads the
// document on the BACKEND, never the slot.
//
// Cadence is the /slots model, not the /props one: these are instantaneous
// values, so freshness is part of the value and a --ui-backend-metrics-interval
// poll is what the bytes pay for (opt-in, default off; the fleet costs ~478
// MB/day of loopback bytes and ~8 640 stdlib connections/day at 10 s, and the
// answer is worth it to the operator who asks, not to every one).
//
// Concurrency: one mutex, a LEAF — the SlotsCache discipline. The health
// poller writes; the C18 gauge pull reads.
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

#include <llmp/util/time.hpp>

namespace llmp::llamacpp {

// The ~1.8 KB core, flat, with the -1 "the backend did not say" sentinel on
// every numeric and "" on the state word (never invented — an absent
// `live.state` is not "idle").
struct BeMetrics {
  // live (instantaneous):
  std::string live_state;    // "generating" | "idle" — what the box SAYS about
                             // itself right now, at backend granularity
  int64_t live_queued = -1;  // the backend's own queue: llmp's queue depth is
  int64_t live_running = -1; // only llmp's side of this number
  int64_t live_waiting = -1;
  int64_t live_admitting = -1;
  int64_t live_outside_slots = -1;
  double live_tok_s = -1.0;  // the backend's decode rate for what it is doing
                             // now (llmp's tps_15s counts ARRIVALS — a
                             // different measure, and the panel says so)
  // totals (monotonic since backend start):
  int64_t requests = -1;
  int64_t prompt_tokens = -1;
  int64_t reused = -1;      // BACKEND KV reuse: `reused / prompt_tokens` is
                            // the box's own hit rate, NOT llmp's cache_hit
  int64_t output_tokens = -1;
  double prompt_ms = -1.0;
  double decode_ms = -1.0;
  // conversation cache (the park/restore KV store under the slots):
  int64_t conv_requests_reused = -1;
  int64_t conv_reused_tokens = -1;
  int64_t conv_parks = -1;
  int64_t conv_restores = -1;
  int64_t conv_evictions = -1;
  int64_t conv_bytes = -1;
  int64_t conv_budget_mib = -1;

  bool present() const {
    return !live_state.empty() || live_queued >= 0 || live_running >= 0 ||
           live_waiting >= 0 || live_admitting >= 0 ||
           live_outside_slots >= 0 || live_tok_s >= 0 || requests >= 0 ||
           prompt_tokens >= 0 || reused >= 0 || output_tokens >= 0 ||
           prompt_ms >= 0 || decode_ms >= 0 || conv_requests_reused >= 0 ||
           conv_reused_tokens >= 0 || conv_parks >= 0 || conv_restores >= 0 ||
           conv_evictions >= 0 || conv_bytes >= 0 || conv_budget_mib >= 0;
  }
};

class MetricsCache {
 public:
  // The SlotsCache ladder IN FULL, unlike PropsCache: there is a flag here
  // (--ui-backend-metrics, default off), so "off" is a real answer a panel
  // must be able to state. Same words, same meanings otherwise.
  enum class State {
    Ok,            // metrics below came from a completed read
    Off,           // polling is not enabled (--no flag); nothing was asked
    Unsupported,   // answered 404/501, or a text/plain /metrics: this is not
                   // a JSON metrics endpoint and never will be — latched
    Unavailable,   // reachable JSON endpoint, failed read (down, timeout, …)
    Pending,       // flag on, backend healthy, the first read has not completed
  };

  struct Entry {
    State state = State::Pending;
    util::TimePoint at{};  // when `metrics` were read (steady_clock; 0 = never)
    std::string note;      // failure detail for the panel; "" when Ok
    BeMetrics metrics;     // the LAST good read (a Failed poll keeps it — the
                           // SlotsCache rule: stale beats memory-holed)
  };

  void put(const std::string& backend, Entry e) {
    std::lock_guard<std::mutex> g(mtx_);
    entries_[backend] = std::move(e);
  }

  // Copy-out, so a reader formatting a document cannot observe the poller's
  // next write halfway through.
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

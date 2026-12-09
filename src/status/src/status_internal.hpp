#pragma once
// status module INTERNAL header — NOT installed, NOT part of the public API.
// Shared plumbing for model.cpp / view.cpp / viewthread.cpp (00-infra §2 file
// layout; public surface stays <llmp/status/*.hpp>).
//
// Contents:
//  - the single console/JSONL output sink (one whole-string write per flush,
//    no tear; §3 "build string then one write"),
//  - pinned console/JSONL rendering helpers (status.md §3 formatters),
//  - bounded-capacity constants,
//  - the model→view-thread wake registry (detail::): emit() notifies the
//    ViewThread condvar through it (status.md §4 "notify the view thread
//    condvar") without adding public API or a lock-order edge (registry lock
//    is a leaf, acquired only L4→leaf; the ViewThread never holds it).
//
// Tier note (component-doctrine #7): src/status is T2 kernel-shared; this file
// is variant-neutral (no threads/sockets inside).

#include <llmp/json/json.hpp>
#include <llmp/status/events.hpp>
#include <llmp/status/model.hpp>
#include <llmp/util/time.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace llmp::status {

// ---- pinned bounds (status.md §4: "Bounded everything") -----------------
inline constexpr size_t kRecentCap      = 256;   // recent request ring
inline constexpr size_t kLiveCap        = 128;   // live map cap (= --max-clients default;
                                                 // llmp-spec §5.1 Options.max_clients)
inline constexpr size_t kBindingCap     = 1024;  // binding mirror cap (= --max-bindings
                                                 // default; LRU drop beyond it)
inline constexpr size_t kBindViewCap    = 64;    // Snapshot.bindings display cap (model.hpp)
inline constexpr size_t kEventRingCap   = 1024;  // per-event delivery ring for Views;
                                                 // drop-oldest under pressure (alerting
                                                 // on overflow is producer-side doctrine,
                                                 // §5.4 EvAlert codes are closed)
inline constexpr int kLiveSamples       = 32;    // t/s sliding-window samples/request

// ---- console/JSONL output sink -------------------------------------------
// stderr identity is part of the contract (status.md §3, --log-json); the
// sink writes to the CURRENT stderr FILE*, so tests may freopen(2) to
// capture, and app may later redirect without touching view code. Writes are
// whole strings: one fwrite per flush call → concurrent emitters never tear
// a line (same discipline as util/log.cpp L5).
void sink_write(const std::string& data);
void sink_flush();

// ---- formatters (status.md §3 pinned spellings) ---------------------------
// Wall-clock "HH:MM:SS" — wall clock is legal in output only (llmp-spec §5).
std::string wall_hhmmss();

// "%g"-style seconds: 2 decimals, trailing zeros trimmed → "0.84s", "12.3s",
// "120s" (all three §3 spellings). Negative clamps to "0s".
std::string fmt_secs(double secs);

// Down-duration compact form: <60 s → fmt_secs; <1 h → "2m11s"; else "1h05m".
std::string fmt_down_duration(util::Duration d);

// Session id display: first 8 chars, UTF-8-boundary safe (llmp-spec §6.4 ids
// are ASCII "p<hex>"; the guard keeps multi-byte text out of broken sequences).
std::string trunc8(std::string_view s);

// 0-decimal fixed (t/s figures "32.5 t/s", "18.2t/s").
std::string fmt_1dp(double v);

// ---- JSONL event records (status.md §3: "one JSON object per event";
// key set is the frozen dashboard contract — additive changes only) --------
// Record shape: {"ts":<ISO8601 wall>,"ev":<name>,<event fields…>} — ts/ev
// first (pinned example). Durations render as *_ms integers (stable across
// re-parses). Sessions are FULL ids (console truncates; JSONL/stats do not
// — status.md §3).
std::string jsonl_line(std::string_view ts, const StatusEvent& ev);

// The per-event field mapping both envelopes share: the JSONL record above and
// the /stats events[] / SSE frame entries (view.cpp render_event). Keeping one
// mapping is what stops the two contracts drifting when an event type changes.
void event_fields(json::Value& o, const StatusEvent& ev);

// ---- model → view-thread wake registry (detail) ----------------------------
namespace detail {
// A running ViewThread registers a wake callback for its model; StatusModel::
// emit() invokes it under L4 (status.md §4: "notify the view thread condvar
// (notify inside the lock)"). The registry mutex is a leaf, only ever taken
// under L4 — never held while acquiring anything else, so L4 stays leaf in
// the observable order graph. Multiple ViewThreads per model: last register
// wins for wake promptness; drain-on-stop semantics make delivery lossless
// either way (bounded tick).
void register_view_wake(const StatusModel* model, std::function<void()> wake);
void unregister_view_wake(const StatusModel* model);
void notify_view_wake(const StatusModel* model);  // cheap no-op when unwatched
}  // namespace detail

}  // namespace llmp::status

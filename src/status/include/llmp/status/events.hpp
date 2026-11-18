#pragma once
#include <cstdint>
#include <string>
#include <variant>

#include <llmp/util/log.hpp>
#include <llmp/util/time.hpp>

namespace llmp::status {

struct EvBackendState  { std::string name; bool healthy; std::string detail; };
struct EvRequestStart  { std::string session, backend, kind /*chat|completion*/;
                         bool stream; uint64_t req_bytes; };
struct EvRequestProgress { std::string session, backend;
                           uint64_t tokens; /* cumulative SSE events */ };
struct EvRequestDone   { std::string session, backend; int status;
                         util::Duration ttft, dur; uint64_t tokens; double tps;
                         bool client_aborted, upstream_failed, retried;
                         // C7c raw perf signals (modules/perf.md §5, decision
                         // #33). prompt_n/prompt_ms/cache_n: upstream timings,
                         // -1/-1.0 = not reported. k_admit/k_end: llmp active
                         // slots on this backend incl. self at admit/done.
                         int64_t prompt_n = -1; double prompt_ms = -1.0;
                         int64_t cache_n = -1; int k_admit = 0, k_end = 0; };
struct EvQueue         { std::string backend /* "" = global */; int depth; };
struct EvQueueTimeout  { std::string session, backend /* "" if global queue */;
                         util::Duration waited; };
struct EvAlert         { std::string code /* all_backends_down|erase_failed|
                                            slots_unsupported|evict_queue_overflow|
                                            probe_iteration_overrun|
                                            state_write_failed|perf_drift_suspect */;
                         // NOTE(m0): spec text had `,` after the comment (parses
                         // as one decl list); `;` is the evident intent.
                         util::LogLevel severity; std::string detail; };
                         // code list is SHARED across llmp variants (additive);
                         // poll-variant-only codes (loop_exception, loop_stall,
                         // bp_stall) are defined there (llmp-spec §5.4)
struct EvSessionBound  { std::string session, backend, reason /*prefix|load|spill*/; };
struct EvSessionEvicted{ std::string session, backend, reason /*ttl|lru|backend_down*/; };
using StatusEvent = std::variant<EvBackendState, EvRequestStart, EvRequestProgress,
                                 EvRequestDone, EvQueue, EvQueueTimeout, EvAlert,
                                 EvSessionBound, EvSessionEvicted>;

class StatusSink {                  // implemented by StatusModel
 public:
  virtual ~StatusSink() = default;
  virtual void emit(const StatusEvent&) = 0;   // never blocks (short lock),
};                                              // non-virtual helper: emit_noop()
// NOTE(m0): the helper above the brace is placed at namespace scope (spec text
// position); "non-virtual" ⇒ plain function that discards an event.
void emit_noop(const StatusEvent&);

extern StatusSink& null_sink();     // default for tests/optional wiring

}  // namespace llmp::status

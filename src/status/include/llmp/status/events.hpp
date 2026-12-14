#pragma once
#include <cstdint>
#include <string>
#include <variant>

#include <llmp/util/log.hpp>
#include <llmp/util/time.hpp>

namespace llmp::status {

struct EvBackendState  { std::string name; bool healthy; std::string detail; };
// The five-argument FORM is the pre-audit record: a start is BORN unstamped
// (tune_via == ""), which both states the invariant "only the measured tier
// ever stamps" in code and keeps the many pre-audit construction sites (all
// lower tiers, all tests) compiling unchanged. The stamped fields are set by
// named assignment — the one producer (the pipeline) copies the Lease's stamp.
struct EvRequestStart  { std::string session, backend, kind /*chat|completion*/;
                         bool stream; uint64_t req_bytes;
                         EvRequestStart() = default;
                         EvRequestStart(std::string s, std::string b, std::string k,
                                        bool st, uint64_t rb)
                             : session(std::move(s)), backend(std::move(b)),
                               kind(std::move(k)), stream(st), req_bytes(rb) {}
                         // M7.1 placement audit (decision #40): WHY this box won,
                         // stamped ONLY by --tune=measured. tune_via == "" means
                         // no stamp and the record serializes byte-identically to
                         // its pre-audit form (the tier freeze). A decision is a
                         // FACT, so it rides the same bus as done/bind: the JSONL
                         // stream is the durable audit log (status.md §4.4).
                         std::string tune_via;     // "hot"|"belief"|"prior"
                         bool tune_keep = false;   // binding kept: priced, NOT chosen
                         std::string tune_runner;  // second-best box ("" = no rival)
                         double tune_ratio = 0.0;  // winner ÷ second score (0 = none)
                         double tune_price = 0.0;  // winner's score = predicted tok/s
                         double tune_alt_hint = 0.0;   // score the hint policy would price
                         double tune_alt_rr = 0.0;     // score the round-robin pick would price
                         bool tune_div_hint = false;   // hint argmax differs from winner
                         bool tune_div_rr = false; };  // rr pick differs from winner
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
// M7.1 tuning audit (decision #40): the measured tier's OWN actions — the
// questions it asks (probe), the moments a belief crosses trust (trust), the
// sessions it relocates (migrate), the curve shapes it learns (fit). All are
// low-cadence facts (probe interval, trust latches, dwell-gated moves); the
// per-request record of WHY lives on EvRequestStart. Emitted ONLY at
// --tune=measured: below that tier these event types never occur, so the
// JSONL stream of a lower tier is byte-identical to v0.5.0's (the freeze).
struct EvTuneProbe   { std::string backend; bool ok; double tps = 0.0;
                       int64_t tokens = 0; int64_t ms = 0; std::string err; };
struct EvTuneTrust   { std::string backend; bool trusted; double n_eff = 0.0; };
struct EvTuneMigrate { std::string session, from, to; double ratio = 0.0; };
struct EvTuneFit     { std::string backend; bool fitted = false;
                       double a1 = 0.0, a2 = 0.0; };
using StatusEvent = std::variant<EvBackendState, EvRequestStart, EvRequestProgress,
                                 EvRequestDone, EvQueue, EvQueueTimeout, EvAlert,
                                 EvSessionBound, EvSessionEvicted,
                                 EvTuneProbe, EvTuneTrust, EvTuneMigrate, EvTuneFit>;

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

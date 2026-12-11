#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <llmp/status/aggregate.hpp>
#include <llmp/status/events.hpp>
#include <llmp/util/ring.hpp>
#include <llmp/util/time.hpp>

namespace llmp::status {

class StatusModel : public StatusSink {          // thread-safe
 public:
  // Tokens/s as the dashboard reads it: the measured 15-second window it puts on
  // the headline and plots, the smoothed value and three load averages beside it,
  // and the best one-second bucket since start. All six are one Throughput read
  // at the snapshot instant (§5.3). The two 15-second figures are different
  // animals on purpose: `win15` COUNTS the last 15 seconds and reaches exactly 0
  // when the fleet goes quiet, `smooth` DECAYS them like top's load averages, so
  // a burst that has passed stays on the screen while it is still 5% of the truth
  // (aggregate.hpp explains what each buys).
  struct RateSnap {
    double smooth = 0, win15 = 0, m1 = 0, m5 = 0, m15 = 0, peak = 0;
  };
  struct LiveReq { std::string session, backend; uint64_t tokens;
                   double est_tps; util::TimePoint start, last_progress;
                   // v0.3 dashboard: the in-flight row needs what the console
                   // line never printed — the request size, and whether this is
                   // a stream (a non-stream row has no decode progress).
                   uint64_t req_bytes = 0; bool stream = false;
                   std::string kind;   // "chat" | "completion"
  };
  struct Record {  // request history entry — status OWNS this shape
                   // (llmp-spec §5.3); proxy supplies values via EvRequestDone
    util::TimePoint t_start, t_head, t_first_token, t_end;
    std::string session /* truncated */, backend;
    uint64_t req_bytes, resp_bytes, sse_events;
    int status; bool client_aborted, upstream_failed, retried; double tps;
  };
  struct BindingInfo { std::string session /* truncated */, backend;
                       size_t depth; util::TimePoint last_seen; };
  // One KV slot, as the backend's own /slots endpoint described it (v0.3). The
  // shape is status's OWN: the model must not learn llamacpp's types just to
  // carry a panel, and a poll that reported fewer fields still renders.
  struct SlotSnap { int64_t id; std::string state;
                    int64_t n_ctx, n_prompt, n_cache, n_predict;
                    bool cache_prompt; bool prefill_only; };
  // One backend's row in the snapshot. `active` is "requests RUNNING here
  // right now", and it is always a COUNT of a state, never a total accrued
  // from events: the C18 lease count where the app pulls that gauge, the
  // `live` sessions bound to the backend where it does not (see the merge in
  // snapshot()). An accrued Start/Done total was #14 — Start is per attempt,
  // Done once (§7.3), so a retried request kept a busy slot forever.
  struct BackendSnap { std::string name, url; int slots, active, queued;
                       bool healthy; std::string warm_holder, last_error;
                       util::TimePoint last_ok, last_down_since /*epoch if up*/;
                       double tps_now;         // sum of live reqs on this backend
                       double tok_per_s_ewma;  // EWMA over completed records
                       uint64_t erase_count;   // via gauge pull (C18)
                       double oldest_lease_age_s;
                       // longest-held active lease on this backend, 0 if none —
                       // stall observability, pinned §5.3, pulled via C18
                       // ---- KV slot detail (v0.3, --ui-slots): also C18-pulled,
                       // never event-fed, because it comes from a POLL whose
                       // freshness is part of the value ----
                       // slots_state is why the panel is empty when it is empty,
                       // so an operator reads an explanation instead of guessing
                       // between "idle fleet", "old llama-server" and "polling is
                       // off": off|pending|unavailable|unsupported|ok.
                       // slots_age_s is the age of the last GOOD read (-1 = never,
                       // and never a lie about freshness on a failed poll);
                       // slots_note carries the failure the panel should name.
                       std::string slots_state = "off";
                       double slots_age_s = -1.0;
                       std::string slots_note;
                       std::vector<SlotSnap> slots_detail;
                       // ---- backend identity (v0.4, /props at first health +
                       // on every down→up). A poll like the KV rows — its
                       // freshness IS part of the value — but with its own
                       // cadence story: fetched ONCE per healthy epoch, so
                       // `props_age_s` answers "when did we ask this backend
                       // who it is", and a growing age on `unavailable` says
                       // the identity on screen is a memory. props_state is
                       // the same vocabulary ladder as slots_state MINUS
                       // "off" (there is no props flag to be off); "pending"
                       // means healthy-but-not-yet-read. The struct carries
                       // strings and sentinels only: status must not learn
                       // llamacpp's types to render a panel.
                       std::string props_state = "pending";
                       double props_age_s = -1.0;
                       std::string props_note;
                       struct PropsSnap {
                         std::string build_info, model_alias;
                         int64_t total_slots = -1;  // -1 = the backend did not
                         int64_t n_ctx = -1;        //    say, never 0
                         bool vision = false;
                         bool sleeping = false;
                         bool present() const {
                           return !build_info.empty() || !model_alias.empty() ||
                                  total_slots >= 0 || n_ctx >= 0 || vision ||
                                  sleeping;
                         }
                       };
                       PropsSnap props;
                       // ---- backend scoreboard (v0.4, vendor /metrics,
                       // --ui-backend-metrics DEFAULT OFF). The polled trio
                       // again: unlike props these values move, so
                       // metrics_age_s is a real poll age and a growing one
                       // says the scoreboard on screen is a memory.
                       // metrics_state carries "off" (this read has a flag);
                       // the numbers keep the -1/"" "the backend did not
                       // say" sentinels, and the field names keep the
                       // BACKEND's words (reused, parks) so no reader blurs
                       // them with llmp's own cache_hit — they measure
                       // different things (llmp-spec §5.3).
                       std::string metrics_state = "off";
                       double metrics_age_s = -1.0;
                       std::string metrics_note;
                       struct MetricsSnap {
                         std::string live_state;
                         int64_t live_queued = -1, live_running = -1,
                                 live_waiting = -1, live_admitting = -1,
                                 live_outside_slots = -1;
                         double live_tok_s = -1.0;
                         int64_t requests = -1, prompt_tokens = -1, reused = -1,
                                 output_tokens = -1;
                         double prompt_ms = -1.0, decode_ms = -1.0;
                         int64_t conv_requests_reused = -1,
                                 conv_reused_tokens = -1, conv_parks = -1,
                                 conv_restores = -1, conv_evictions = -1,
                                 conv_bytes = -1, conv_budget_mib = -1;
                         bool present() const {
                           return !live_state.empty() || live_queued >= 0 ||
                                  live_running >= 0 || live_waiting >= 0 ||
                                  live_admitting >= 0 ||
                                  live_outside_slots >= 0 ||
                                  live_tok_s >= 0 || requests >= 0 ||
                                  prompt_tokens >= 0 || reused >= 0 ||
                                  output_tokens >= 0 || prompt_ms >= 0 ||
                                  decode_ms >= 0 || conv_requests_reused >= 0 ||
                                  conv_reused_tokens >= 0 || conv_parks >= 0 ||
                                  conv_restores >= 0 || conv_evictions >= 0 ||
                                  conv_bytes >= 0 || conv_budget_mib >= 0;
                         }
                       };
                       MetricsSnap metrics;

                       // ---- measured-tier idle probe ledger (M7, §7.1): the
                       // synthetic solo decodes this backend was asked to run
                       // to re-open the trust gate. C18-pulled from the app's
                       // ledger like erase_count — the ticker writes it, the
                       // snapshot only carries it. Rendering rule (view.cpp):
                       // absent until the first attempt, so a world without
                       // --tune=measured renders exactly as before.
                       uint64_t probing_requests = 0, probing_ok = 0,
                                probing_tokens = 0;

                       // ---- load and the ledger (v0.3 dashboard). Event-fed,
                       // unlike the polled KV rows: every number below came from
                       // an arrival this model was told about. ----
                       RateSnap rate;         // smoothed tokens/s (aggregate.hpp)
                       Totals totals;         // since start, exact
                     };
  struct Snapshot { std::vector<BackendSnap> backends;
                    std::vector<LiveReq> live;
                    std::vector<BindingInfo> bindings;  // newest last_seen first,
                                                        // cap 64 (total in count)
                    int clients_active;         // http::Server worker conns
                    int queue_depth, bindings_total, in_flight;
                    double queued_oldest_age_s; // head-of-queue waiter age,
                                                // global (C18 gauge; §5.3)
                    std::vector<Record> recent; // ring contents, newest first
                    // ---- fleet-wide load and ledger (v0.3 dashboard). The
                    // rates come from the fleet's OWN meter (so its peak is a
                    // peak of the fleet, not a sum of per-backend peaks), and
                    // the averages are the exact sum of the backends' kernels —
                    // linearity makes those two statements agree (aggregate.hpp).
                    RateSnap fleet_rate;
                    Totals fleet_totals;
                    util::TimePoint t; };
  void emit(const StatusEvent&) override;       // applies event to state
  Snapshot snapshot(util::TimePoint now) const;
  // gauges pulled (not pushed) at snapshot time — app wires providers:
  void set_pull_gauges(std::function<void(Snapshot&)>);

  // ADDITIVE (M2, judgment call — report): per-event delivery for Views.
  // §3 console lines (done/backend/bind/timeout/alert) and §3 JSONL records
  // are PER-EVENT and exactly-once per View; the converging Snapshot cannot
  // express transients (queue timeouts, alerts, bind reasons), so Views read
  // a bounded delivery ring here instead of a second read path (snapshot()
  // stays the only STATE read path, status.md §4). Each View keeps its own
  // cursor (last seq seen; 0 = "from the beginning"); ring drops oldest
  // under pressure (bounded memory). Returned oldest→newest.
  // `t` is the arrival stamp emit() gives every event (see the NOTE there): the
  // /stats events[] and SSE frames must render an age, and a ring entry that
  // only carries a payload would render "0s ago" for all of them.
  struct IndexedEvent { uint64_t seq; util::TimePoint t; StatusEvent ev; };
  std::vector<IndexedEvent> events_since(uint64_t seq) const;
  // Highest delivery seq issued so far (0 = nothing emitted). The stream needs
  // it to tell "you are all caught up" apart from "that cursor is from a
  // previous run of this process" — seq restarts at 1 when llmp restarts, and a
  // reader resuming from a stale high number would otherwise wait forever for
  // events that, from its point of view, already happened.
  uint64_t events_newest() const;

 private:
  // Real mutable state (L4-guarded). NOTE(m0): placeholder comment superseded
  // at M2 — the model needs event-mirror state to answer snapshot() at all;
  // public signatures unchanged (private storage only).
  struct BackendMirror {
    std::string name;
    std::string url;                  // gauge-owned (C18)
    int slots = 0;                    // gauge-owned
    // No `active` here, on purpose (#14). Start fires per attempt and Done
    // once (§7.3), so a mirror of that pair is a counter of UNPAIRED events
    // and kept the difference forever. snapshot() counts the live map for a
    // row the events alone created (see live_on there).
    int queued = 0;                   // gauge PUSH, not a mirror of a pair:
    // EvQueue carries the ABSOLUTE depth, so a missed or repeated event makes
    // this stale for one pull and never accumulates. That is the whole
    // difference between this field and the `active` it sits next to on the
    // card, and the reason only one of the two could drift.
    bool healthy = false;             // §7.4 Unknown until EvBackendState —
    bool healthy_seen = false;        // rendered as unhealthy (not a candidate)
    std::string warm_holder;          // gauge-owned
    std::string last_error;
    util::TimePoint last_ok{};
    util::TimePoint last_down_since{};  // epoch while up (contract above)
    double tok_ewma = 0.0;            // EWMA (α=0.3) over done-record tps
    // ---- v0.3 dashboard: load and the ledger, fed by the same events ----
    Throughput rate;                  // tokens/s, load-average windows
    Totals totals;                    // since start; .peak_active is this
                                      // mirror's high-water active count
  };
  struct Sample { util::TimePoint t; uint64_t tokens; };
  struct TpsEstimator {               // status.md §4: 2 s sliding window,
    std::deque<Sample> samples;       // EWMA α=0.3, event-driven
    double est = 0.0;
    void add(util::TimePoint t, uint64_t tokens);
  };
  struct LiveMirror {
    std::string session, backend;     // FULL ids (views truncate for console)
    uint64_t tokens = 0;
    uint64_t req_bytes = 0;           // from EvRequestStart (Done has no
                                      // req_bytes field — carried to Record)
    bool stream = false;              // v0.3: from EvRequestStart, for /stats
    std::string kind;                 // "chat" | "completion"
    util::TimePoint start{}, last_progress{};
    TpsEstimator tps;
  };
  struct BindingMirror {
    std::string session, backend;
    size_t depth = 1;
    util::TimePoint last_seen{};
  };
  struct Impl {                       // everything below guarded by mtx (L4)
    std::mutex mtx;
    std::unordered_map<std::string, BackendMirror> backends;  // key = name
    std::unordered_map<std::string, LiveMirror> live;         // key = session
    std::unordered_map<std::string, BindingMirror> bindings;  // key = session
    util::FixedRing<Record, 256> recent;  // status.md §4: recent ring 256
    std::deque<IndexedEvent> events;      // delivery ring, cap 1024,
                                          // drop-oldest
    uint64_t seq_next = 1;                // next event seq to assign
    uint64_t seq_dropped = 0;             // events dropped from ring front
    int global_queue = 0;                 // EvQueue backend == ""
    bool have_global_queue = false;
    // v0.3 dashboard: the fleet's OWN throughput meter. Its averages are the
    // same numbers you get by adding the backends' (kernels are linear — the
    // test pins it), but its peak is the peak of the whole fleet in one second,
    // which no sum of per-backend peaks can give.
    Throughput fleet_rate;
    int64_t fleet_peak_active = 0;    // high-water of live.size() == in_flight
  };
  std::function<void(Snapshot&)> pull_gauges_;  // M0 placeholder state
  mutable Impl impl_;                  // L4-guarded; const snapshot()/
};                                     // events_since() lock it too

// Event-bus COMPOSITION (modules/perf.md §5, decision #33): delivers every
// event to all targets in registration order — the app wires
// {StatusModel, PerfTap, …}. Targets are NOT owned; thread-safety rides on
// the targets (each has its own lock). Emitting from worker threads is fine.
class FanoutSink final : public StatusSink {
 public:
  explicit FanoutSink(std::vector<StatusSink*> targets)
      : targets_(std::move(targets)) {}
  void emit(const StatusEvent& ev) override {
    for (StatusSink* t : targets_) t->emit(ev);
  }

 private:
  std::vector<StatusSink*> targets_;
};

}  // namespace llmp::status

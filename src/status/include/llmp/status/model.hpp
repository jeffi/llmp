#pragma once
#include <functional>
#include <string>
#include <vector>

#include <llmp/status/events.hpp>
#include <llmp/util/time.hpp>

namespace llmp::status {

class StatusModel : public StatusSink {          // thread-safe
 public:
  struct LiveReq { std::string session, backend; uint64_t tokens;
                   double est_tps; util::TimePoint start, last_progress; };
  struct Record {  // request history entry — status OWNS this shape
                   // (llmp-spec §5.3); proxy supplies values via EvRequestDone
    util::TimePoint t_start, t_head, t_first_token, t_end;
    std::string session /* truncated */, backend;
    uint64_t req_bytes, resp_bytes, sse_events;
    int status; bool client_aborted, upstream_failed, retried; double tps;
  };
  struct BindingInfo { std::string session /* truncated */, backend;
                       size_t depth; util::TimePoint last_seen; };
  struct BackendSnap { std::string name, url; int slots, active, queued;
                       bool healthy; std::string warm_holder, last_error;
                       util::TimePoint last_ok, last_down_since /*epoch if up*/;
                       double tps_now;         // sum of live reqs on this backend
                       double tok_per_s_ewma;  // EWMA over completed records
                       uint64_t erase_count;   // via gauge pull (C18)
                       double oldest_lease_age_s; };  // longest-held active lease
                       // on this backend, 0 if none — stall observability,
                       // pinned §5.3 field list, pulled via C18 (Router::snapshot)
  struct Snapshot { std::vector<BackendSnap> backends;
                    std::vector<LiveReq> live;
                    std::vector<BindingInfo> bindings;  // newest last_seen first,
                                                        // cap 64 (total in count)
                    int clients_active;         // http::Server worker conns
                    int queue_depth, bindings_total, in_flight;
                    double queued_oldest_age_s; // head-of-queue waiter age,
                                                // global (C18 gauge; §5.3)
                    std::vector<Record> recent; // ring contents, newest first
                    util::TimePoint t; };
  void emit(const StatusEvent&) override;       // applies event to state
  Snapshot snapshot(util::TimePoint now) const;
  // gauges pulled (not pushed) at snapshot time — app wires providers:
  void set_pull_gauges(std::function<void(Snapshot&)>);

 private:
  std::function<void(Snapshot&)> pull_gauges_;  // M0 placeholder state
};

}  // namespace llmp::status

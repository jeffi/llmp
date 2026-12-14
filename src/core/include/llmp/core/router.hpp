#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <llmp/core/backend.hpp>
#include <llmp/core/digest.hpp>
#include <llmp/core/session.hpp>
#include <llmp/status/events.hpp>
#include <llmp/util/options.hpp>
#include <llmp/util/time.hpp>

namespace llmp::core {

// NOTE(m0): forward declarations — SelectionPolicy lives in policy.hpp (which
// includes this header for RouteRequest); AffinityIndex in affinity.hpp.
// Router is fwd-declared here so Lease (above its definition) can name it.
class SelectionPolicy;
class AffinityIndex;
class Router;

// Affinity resolution outcome with hit depth (M6d load tier): backend 0 =
// no hit. hit_depth = leading checkpoints of the queried digest that match
// (affinity resolve); hit_bytes is the Router-annotated byte translation
// (digest hit_bytes_for) — filled only in the scoring view of RouteRequest.
struct AffinityInfo { BackendId backend = 0; size_t hit_depth = 0;
                      size_t hit_bytes = 0; };

struct RouteRequest { SessionKey session; const PromptDigest* digest;
                      std::string_view model; util::TimePoint now;
                      std::vector<BackendId> exclude;  // retry blacklist (§7.3)
                      // M6d: scoring-view annotation stamped by the Router
                      // under L3 just before the selection loop; callers
                      // leave the default {0} ⇒ "no hit" (static policies
                      // ignore it entirely — v0.1.1 behavior unchanged).
                      AffinityInfo affinity = {};
                      // M6e cache tier: true while the BOUND backend is full
                      // and the spill candidates are being scored (the
                      // request was evicted by capacity, not choosing sides).
                      bool bound_overflow = false; };
enum class Reject { QueueTimeout, NoHealthyBackend, Shutdown, BoundFull };
// BoundFull: at-enqueue policy rejection (§7.2; llmp-spec §5.2)

// M7.1 placement audit stamp (decision #40): what a §7.1 decision SAID.
// Produced only when the policy explains itself (price_source > 0 ⇒
// --tune=measured); everywhere else it stays default-zero, travels in the
// Lease unread, and emits nothing (the tier freeze). `price` is the winner's
// score — a predicted tok/s; the ALT scores price the box a naive policy
// would have chosen with the SAME formula the measured tier used: they are
// QUOTES of an unchosen world, labeled as such downstream (the usd_priced
// doctrine, llmp-spec §5.3), never invoices.
struct TuneStamp {
  int via = 0;                        // 1 hot bin · 2 trusted belief · 3 cold prior
  bool keep = false;                  // the binding was KEPT: priced, not chosen
  BackendId runner = 0;               // second-best candidate (0 = no rival)
  std::string runner_name;            // resolved while L3 is held
  double ratio = 0.0;                 // winner ÷ second score (0 = no rival)
  double price = 0.0;                 // winner's score (predicted tok/s)
  double alt_hint = 0.0;              // score of the static-HINT argmax's box
  double alt_rr = 0.0;                // score of the round-ROBIN pick's box
  bool div_hint = false;              // hint argmax ≠ winner
  bool div_rr = false;                // round-robin pick ≠ winner
};

class Lease {                        // move-only RAII; ctor private (Router makes)
 public:
  Lease(Lease&&); Lease& operator=(Lease&&); ~Lease();
  BackendId backend() const; Backend& backend_ref() const;
  // M7.1 audit (decision #40): the decision that produced THIS admit. Zero
  // (via == 0) unless the measured tier stamped it — the pipeline copies the
  // nonzero stamp onto EvRequestStart, which is how `why` reaches the audit
  // record. Public only because the pipeline reads it; nothing here is a
  // placement input (core.md §2: placement consumes scores, not stamps).
  const TuneStamp& tune_stamp() const { return tune_; }

 private:
  friend class Router;
  Lease(Router* router, BackendId id, std::string session, TuneStamp tune = {});
  Router* router_ = nullptr;
  BackendId id_ = 0;
  // NOTE(M3): the session this Lease was admitted for. release() is session-
  // less by frozen signature, but §7.1 pins "on release: warm_holder =
  // session" — the Lease is the only witness of WHICH session released, so it
  // carries the id to lease_release(). PRIVATE only (§2 surface unchanged).
  std::string session_;
  bool holds_ = false;               // moved-from Lease is inert (core.md §3)
  TuneStamp tune_;                   // M7.1 audit copy of the decision
};

using TicketId = uint64_t;           // == the §7.2 ticket number
// Completion fires EXACTLY ONCE per ticket with the final outcome; invoked
// on the thread that caused the transition, AFTER the core lock (L3) is
// released — AdmitFn must never run under L3 (it may re-enter Router).
using AdmitFn = std::function<void(std::variant<Lease, Reject>)>;

// Abort probe for the blocking wrapper — THREADED BUILD ONLY (llmp-spec
// §5.2; consumed by router_wait.cpp; the poll variant cancels tickets from
// events instead).
using CancelFn = std::function<bool()>;

class Router {          // ticket-first admission kernel (SHARED with the future
                       // poll variant); owns wait queues; sole mutator of
                       // Backend::active; kernel ops never block
 public:
  struct ResolutionSink { virtual void submit(std::function<void()>) = 0; };
  Router(BackendRegistry&, AffinityIndex&, SelectionPolicy&, const util::Options&,
         status::StatusSink* = nullptr, ResolutionSink* = nullptr);
  // ResolutionSink = SHARED ctor surface (poll core.md §2): nullptr ⇒ AdmitFn
  // fires inline at pass end on the causing thread (= the threaded law, §4.4).
  // Never blocks. Immediate Lease if admitted now; TicketId if queued (`done`
  // fires later — the only outcome channel for queued tickets; QueueTimeout
  // is ALWAYS a ticket outcome); immediate Reject ONLY for no-candidates-at-
  // enqueue cases (NoHealthyBackend/Shutdown, plus BoundFull when policy
  // Reject binds a full backend §7.2; done not called). Bound tickets:
  // per-backend FIFO, policy Wait|Spill|Reject per §7.2; unbound: single
  // global FIFO, re-scored every pass. `timeout` is recorded on the ticket —
  // nothing fires it by itself (see expire_ticket).
  std::variant<Lease, TicketId, Reject> try_acquire(const RouteRequest&,
                                                    util::Duration timeout,
                                                    AdmitFn done);
  // Timeout seam: resolves done(Reject::QueueTimeout) + EvQueueTimeout emit +
  // EvQueue leave; no-op if the ticket is already resolved.
  void expire_ticket(TicketId);
  // Idempotent; resolves done(why) + EvQueue(depth-1); FIRST RESOLVER WINS,
  // later resolution attempts are no-ops (§2 pass rule).
  void cancel_ticket(TicketId, Reject why);
  // Shutdown latch (both variants; app shutdown step ②): latches — new
  // try_acquire returns at-enqueue Reject::Shutdown and every queued ticket
  // is cancel_ticket(id, Shutdown). Idempotent.
  void begin_shutdown();
  // Blocking convenience — THREADED BUILD ONLY (separate TU `router_wait.cpp`;
  // the poll build compiles the kernel without it): try_acquire, and if
  // Ticket waits on a ticket-local condvar (L8, llmp-spec §4.4) in ≤ 250 ms
  // slices evaluating `cancel`. Returns the same variant the AdmitFn would
  // have received.
  std::variant<Lease, Reject> acquire(const RouteRequest&, util::Duration timeout,
                                      const CancelFn& cancel);
  void release(BackendId, util::TimePoint now);       // Lease dtor calls this
  // Health state machine (llmp-spec §7.4): Unknown|Healthy|Unhealthy per
  // backend, Unknown (pre-first-probe) is never a candidate. ok=false
  // transitions immediately: evict bindings, clear warm_holder, emit
  // EvBackendState + EvSessionEvicted(reason=BackendDown), and — policy Spill —
  // immediately re-decide bound waiters; policy Wait keeps them queued.
  void on_health(BackendId, bool ok, std::string err, util::TimePoint);
  int queued_total() const;  int queued_for(BackendId) const;
  // /stats snapshot (copies under lock):
  struct BackendStats { util::BackendOpt cfg; int active, queued; bool healthy;
                        std::string warm_holder, last_error;
                        util::TimePoint last_used, down_since;
                        double oldest_lease_age_s; };  // longest-held active
                        // lease on this backend, 0 if none (llmp-spec §5.3;
                        // Router records each lease's acquisition time)
  std::vector<BackendStats> snapshot(util::TimePoint) const;
  double queued_oldest_age(util::TimePoint) const;    // age of the head-of-queue
                       // waiter, global (llmp-spec §5.3 totals
                       // queued_oldest_age_s; pulled via C18)

 private:
  friend class Lease;
  // NOTE(M3): PRIVATE helpers/storage only — every PUBLIC signature above is
  // the frozen contract. Ticket kernel internals per llmp-spec §7.2/core.md §2.
  struct Ticket {
    TicketId id = 0;
    bool bound = false;              // true → per-backend bound FIFO
    BackendId backend = 0;           // bound-to backend
    std::string session;             // copy for events (EvQueueTimeout)
    std::vector<BackendId> exclude;  // re-checked on every wake (§7.3)
    util::Duration timeout = util::indefinite();
    util::TimePoint enqueued{};
    AdmitFn done;                    // may be empty — resolution still applies
    bool resolved = false;           // FIRST RESOLVER WINS (core.md §2)
  };
  struct Resolution {
    AdmitFn fn;
    std::variant<Lease, Reject> outcome;
  };

  void run_pass(util::TimePoint now, std::vector<Resolution>& out);
  // Score all candidates per §7.1; tie-break fewer active → least last_used →
  // lexicographic name. `forbid` adds a spill-excluded backend (0 = none).
  // `stamp` (M7.1 audit, decision #40) receives the decision's byproducts —
  // runner-up, ratio, and the naive-policy alternatives — WITHOUT selection
  // consulting any of them; nullptr below the measured tier keeps this loop
  // byte-for-byte v0.5.0's for every lower tier.
  BackendId best_locked(const RouteRequest& req, BackendId forbid,
                        TuneStamp* stamp = nullptr);
  BackendId admit_locked(Backend* b, const std::string& session,
                         util::TimePoint now);
  TicketId enqueue_locked(bool bound, BackendId backend, const RouteRequest& req,
                          util::Duration timeout, AdmitFn done);
  // Returns true when the ticket existed and was unresolved. Fires EvQueue
  // leave; caller runs the pass + flushes `out` (wake-source law, §4.4).
  bool resolve_locked(TicketId id, Reject why, std::vector<Resolution>& out);
  void flush(std::vector<Resolution>& out);
  // NOTE(M3): `session` attributes the §7.1 warm refresh on release (the
  // Lease dtor knows it; the frozen public release() does not → nullptr keeps
  // the holder as-admitted).
  void release_locked(BackendId id, util::TimePoint now,
                      const std::string* session);  // shared body
  // NOTE(M3): body of Lease::~Lease() (Lease is a friend): locks L3, stamps
  // with last_now_ (see NOTE(M3) on last_now_), drives the pass, flushes.
  void lease_release(BackendId id, const std::string& session);
  int queued_total_locked() const;
  int queued_for_locked(BackendId backend) const;
  Ticket* head_locked(bool bound, BackendId backend, TicketId* out_id);
  bool any_healthy_locked() const;
  bool all_down_locked() const;  // ≥1 backend AND every one Unhealthy (§7.4)
  void seen(util::TimePoint t) { if (t > last_now_) last_now_ = t; }

  BackendRegistry& reg_;
  AffinityIndex& affinity_;
  SelectionPolicy& policy_;
  const util::Options& opts_;
  status::StatusSink* sink_;
  ResolutionSink* resolution_;
  // NOTE(M3): L3 — the single core lock (core.md §2). AffinityIndex nests its
  // own documented internal lock inside L3 (affinity.hpp NOTE(M3)); AdmitFn
  // fires only after this lock is released (§4.4).
  mutable std::mutex mtx_;
  // NOTE(M3): latest injected clock value (max over every now-taking call).
  // Lease::~Lease() has no time parameter and util::now() is banned in the
  // kernel (core.md hard rule), so a lease-release-driven `release` uses the
  // last injected time: under the fake clock a test advances time THEN
  // destroys the Lease → warm_since lands exactly on the fake release moment
  // (llmp-spec §7.1 "cache complete"); in production every acquire/release
  // refreshes it with the wall clock, so staleness ≤ one request. Resolved
  // ambiguity, reported per core.md §4.
  util::TimePoint last_now_{};
  bool shutdown_ = false;
  TicketId next_ticket_ = 0;  // ONE monotonic counter across all queues (§7.2)
  std::map<TicketId, Ticket> tickets_;  // ordered by id == FIFO order
  // NOTE(M3): one record per HELD lease (vector, not map: equal fake-clock
  // `now` values are common and a map keyed on TimePoint would silently drop
  // concurrent admits, corrupting the age gauge). `session` feeds the §7.1
  // warm refresh attributed by the Lease dtor.
  struct LeaseRec { BackendId backend; std::string session; };
  std::vector<std::pair<util::TimePoint, LeaseRec>> lease_times_;
  bool all_down_ = false;               // all-backends-down latch (§7.4)
  util::TimePoint all_down_since_{};    // moment the LAST healthy backend fell
  // M7.1 audit (decision #40): the round-robin BASELINE's rotation pointer,
  // advanced only when a stamped decision is taken (the measured tier). It
  // is never a placement input — removing it entirely would not move one
  // request: the divergence counters are read-only about the fleet.
  BackendId audit_rr_cursor_ = 0;
};

}  // namespace llmp::core

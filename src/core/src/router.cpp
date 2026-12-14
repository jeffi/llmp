// Router — ticket-first admission kernel (llmp-spec §7.1–§7.4, core.md §2).
// THE kernel law: every operation mutates state under L3 (mtx_), collects
// resolutions into a local list, and fires AdmitFn ONLY after L3 is released.
// Pure logic: no I/O, no logging, no threads, no util::now() — every wake
// source carries an injected `now`; the single clock seam for Lease-dtor
// releases is `last_now_` (router.hpp NOTE(M3)).
#include <llmp/core/router.hpp>

#include <llmp/core/affinity.hpp>
#include <llmp/core/digest.hpp>
#include <llmp/core/policy.hpp>

#include <algorithm>
#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace llmp::core {

// ---- Lease (move-only RAII; Router is the only maker — private ctor) --------
Lease::Lease(Router* router, BackendId id, std::string session, TuneStamp tune)
    : router_(router),
      id_(id),
      session_(std::move(session)),
      holds_(true),
      tune_(std::move(tune)) {}
Lease::Lease(Lease&& o)
    : router_(o.router_),
      id_(o.id_),
      session_(std::move(o.session_)),
      holds_(o.holds_),
      tune_(std::move(o.tune_)) {  // the audit stamp travels with the admit
  // NOTE(M3): the frozen header declares the moves without noexcept; kept
  // verbatim (a spec amendment would be needed to add it — variant<Lease,...>
  // stays valid, just with a throwing move path).
  o.router_ = nullptr;  // moved-from Lease is inert (core.md §3)
  o.holds_ = false;
}
Lease& Lease::operator=(Lease&& o) {
  if (this != &o) {
    if (holds_ && router_) router_->lease_release(id_, session_);  // exactly-once
    router_ = o.router_;
    id_ = o.id_;
    session_ = std::move(o.session_);
    holds_ = o.holds_;
    tune_ = std::move(o.tune_);
    o.router_ = nullptr;
    o.holds_ = false;
  }
  return *this;
}
Lease::~Lease() {
  // Implicitly noexcept (M0 note stands): lease_release only takes L3 and
  // mutates maps; nothing throws short of OOM. Safe on any thread including
  // exception unwinding (llmp-spec §4.4).
  if (!holds_ || !router_) return;
  Router* r = router_;
  const BackendId id = id_;
  router_ = nullptr;  // inert before calling out — dtor is exactly-once
  holds_ = false;
  r->lease_release(id, session_);
}
BackendId Lease::backend() const { return id_; }
Backend& Lease::backend_ref() const {
  // Router outlives every Lease it minted (app shutdown drains workers first,
  // llmp-spec §4.4); the registry lookup never fails for a minted id.
  return *router_->reg_.by_id(id_);
}

// ---- Router ------------------------------------------------------------------
Router::Router(BackendRegistry& reg, AffinityIndex& affinity, SelectionPolicy& policy,
               const util::Options& opts, status::StatusSink* sink,
               ResolutionSink* resolution)
    : reg_(reg), affinity_(affinity), policy_(policy), opts_(opts), sink_(sink),
      resolution_(resolution) {
  // NOTE(M3): core-internal wiring (core.md §2 sweep note — "a callback the
  // Router registers, no I/O"). The index invokes warm_clear only AFTER
  // releasing its own lock, so taking L3 here cannot invert L3 → index-lock.
  affinity_.set_warm_clear([this](std::string_view session, BackendId id) {
    std::lock_guard<std::mutex> g(mtx_);
    if (Backend* b = reg_.by_id(id))
      if (b->warm_holder.has_value() && b->warm_holder.value() == session)
        b->warm_holder.reset();
  });
  affinity_.set_name_fn([this](BackendId id) -> std::string {
    const Backend* b = reg_.by_id(id);  // cfg is immutable post-construction
    return b ? b->cfg.name : std::to_string(id);
  });
}

namespace {
// A candidate blacklist check (§7.3): shared by best_locked's audit baselines
// and every admission path in this TU.
bool excludes(const std::vector<BackendId>& ex, BackendId id) {
  return std::find(ex.begin(), ex.end(), id) != ex.end();
}
}  // namespace

bool Router::any_healthy_locked() const {
  for (Backend* b : reg_.all())
    if (b->healthy()) return true;
  return false;
}

bool Router::all_down_locked() const {
  bool any = false;
  for (Backend* b : reg_.all()) {
    if (b->health != HealthState::Unhealthy) return false;
    any = true;
  }
  return any;  // Unknown does not count as down (§7.4: down means Unhealthy)
}

BackendId Router::best_locked(const RouteRequest& req, BackendId forbid,
                              TuneStamp* stamp) {
  Backend* sel = nullptr;
  double best = -1.0;
  // M7.1 audit byproducts (decision #40). Selection never consults them:
  // the tie-break chain below runs untouched, and `stamp == nullptr` (every
  // tier below measured, and every non-decision path) skips all of it, so
  // lower tiers execute exactly v0.5.0's loop.
  Backend* second = nullptr;
  double second_s = -1.0;
  Backend* hint_pick = nullptr;  // the static-HINT argmax's box
  Backend* rr_pick = nullptr;    // the round-robin continuation's box
  if (stamp) {
    *stamp = TuneStamp{};
    // The static-HINT baseline: the all-cold §7.1 formula speed/(active+1)
    // — the operator's WORDS priced at the load they cannot see. A naive
    // baseline on purpose: the audit asks "did the measurements change
    // anything the hints already knew", not "did we beat the cache tier".
    double hint_best = -1.0;
    // The round-robin baseline: the rotation continued from the last stamped
    // decision — the policy that knows nothing except order.
    auto all = reg_.all();
    size_t start = 0;
    for (size_t i = 0; i < all.size(); ++i)
      if (all[i]->id == audit_rr_cursor_) { start = i + 1; break; }
    for (size_t i = 0; i < all.size(); ++i) {
      Backend* b = all[(start + i) % all.size()];
      if (b->id == forbid || !b->healthy() || b->active >= b->cfg.slots ||
          excludes(req.exclude, b->id))
        continue;
      const double h = b->cfg.speed / static_cast<double>(b->active + 1);
      if (!hint_pick || h > hint_best) { hint_pick = b; hint_best = h; }
      if (!rr_pick) rr_pick = b;  // first from the cursor IS the rr pick
    }
  }
  for (Backend* b : reg_.all()) {
    if (b->id == forbid) continue;
    // M6d load tier: per-backend queue depth projection (bound FIFO only —
    // the same queue this candidate would join). Static policies never read
    // it; no other reader exists, so stamping in place is safe under L3.
    b->queued_hint = queued_for_locked(b->id);
    const double s = policy_.score(*b, req);  // pure by contract (core.md §2)
    if (s < 0.0) continue;                    // not a candidate (§7.1)
    bool take = false;
    if (!sel) take = true;
    else if (s != best) take = s > best;
    else if (b->active != sel->active) take = b->active < sel->active;      // §7.1
    else if (b->last_used != sel->last_used) take = b->last_used < sel->last_used;
    else take = b->cfg.name < sel->cfg.name;                                // §7.1
    if (take) {
      if (stamp && sel && (!second || best > second_s)) { second = sel; second_s = best; }
      sel = b;
      best = s;
    } else if (stamp && (!second || s > second_s)) {
      second = b;
      second_s = s;
    }
  }
  if (stamp && sel) {
    stamp->via = policy_.price_source(*sel, sel->active + 1);
    if (stamp->via > 0) {  // a tier that explains itself stamps; one that
                           // does not leaves the zero stamp ⇒ no event fields
      stamp->price = best;
      if (second && second != sel) {
        stamp->runner = second->id;
        stamp->runner_name = second->cfg.name;
        if (second_s > 0.0) stamp->ratio = best / second_s;
      }
      // The alternative worlds: what the naive policy's box would have been
      // WORTH, priced by the SAME scoring that priced the winner — the only
      // honest common unit (quote doctrine, llmp-spec §5.3). A baseline with
      // no candidate (all filtered) stays 0/div=false: nothing to compare.
      if (hint_pick) {
        const double hs = policy_.score(*hint_pick, req);
        if (hs > 0.0) {
          stamp->alt_hint = hs;
          stamp->div_hint = hint_pick->id != sel->id;
        }
      }
      if (rr_pick) {
        const double rs = policy_.score(*rr_pick, req);
        if (rs > 0.0) {
          stamp->alt_rr = rs;
          stamp->div_rr = rr_pick->id != sel->id;
        }
      }
      audit_rr_cursor_ = sel->id;  // the rotation continues from reality
    }
  }
  return sel ? sel->id : 0;
}

BackendId Router::admit_locked(Backend* b, const std::string& session,
                               util::TimePoint now) {
  b->active += 1;
  b->last_used = now;
  b->warm_holder = session;  // warm set at ADMIT (§7.1)
  b->warm_since = now;
  lease_times_.push_back({now, LeaseRec{b->id, session}});  // §5.3/C18 + §7.1
  return b->id;
}

Router::Ticket* Router::head_locked(bool bound, BackendId backend,
                                    TicketId* out_id) {
  for (auto& [id, t] : tickets_) {  // ascending ticket id == FIFO (one counter)
    if (t.resolved) continue;
    if (t.bound != bound) continue;
    if (bound && t.backend != backend) continue;
    if (out_id) *out_id = id;
    return &t;
  }
  return nullptr;
}

int Router::queued_total_locked() const {
  int n = 0;
  for (const auto& [id, t] : tickets_) {
    (void)id;
    if (!t.resolved) ++n;
  }
  return n;
}

int Router::queued_for_locked(BackendId backend) const {
  int n = 0;
  for (const auto& [id, t] : tickets_) {
    (void)id;
    if (!t.resolved && t.bound && t.backend == backend) ++n;
  }
  return n;
}

// One admission pass (§7.2 "Admission pass"): runs under L3, collects into
// `out`, never fires callbacks. Called by every wake source.
void Router::run_pass(util::TimePoint now, std::vector<Resolution>& out) {
  // Spill policy re-decides bound waiters of backends that are no longer
  // healthy (core.md §2): convert them to global tickets FIRST, preserving
  // ticket numbers (fairness), then the sweeps below re-run §7.1 for them.
  // NOTE(M3) churn: the join's bound EvQueue gets its matching leave here and
  // the ticket re-joins the global queue — every join/leave pair stays
  // balanced, depths exact (interpretation recorded in
  // test_health_states::spill_policy_redecides_bound_waiters_on_down).
  if (opts_.bound_full_policy == util::BoundFullPolicy::Spill) {
    std::vector<TicketId> requeue;
    for (auto& [id, t] : tickets_)
      if (!t.resolved && t.bound) {
        const Backend* b = reg_.by_id(t.backend);
        if (!b || !b->healthy()) requeue.push_back(id);
      }
    for (const TicketId id : requeue) {
      Ticket& t = tickets_[id];
      const BackendId old = t.backend;
      t.bound = false;
      t.backend = 0;
      if (sink_)
        sink_->emit(status::EvQueue{reg_.by_id(old)->cfg.name, queued_for_locked(old)});
      if (sink_) sink_->emit(status::EvQueue{std::string{}, queued_total_locked()});
    }
  }

  // All-down latch + grace (§7.4): entering all-down alerts ONCE; waiters are
  // rejected with NoHealthyBackend only after all backends have been unhealthy
  // continuously ≥ one full health window, measured from the moment the LAST
  // healthy one fell (all_down_since_, set on the transition — equivalent to
  // the §2 "tracked via last_ok" phrasing and immune to a backend that was
  // never probed). NOTE(M3): a brand-new all-down request rejects at-enqueue
  // in try_acquire; this branch releases ALREADY-queued waiters.
  const bool down = all_down_locked();
  if (down && !all_down_) {
    all_down_ = true;
    all_down_since_ = now;
    if (sink_)
      sink_->emit(status::EvAlert{"all_backends_down", util::LogLevel::Warn,
                                  "all backends unhealthy"});
  } else if (!down && all_down_) {
    all_down_ = false;  // recovery is implicit via EvBackendState (core.md §2)
  }
  if (all_down_ && now - all_down_since_ >= opts_.health_interval) {
    std::vector<TicketId> ids;
    for (auto& [id, t] : tickets_)
      if (!t.resolved) ids.push_back(id);
    for (const TicketId id : ids) resolve_locked(id, Reject::NoHealthyBackend, out);
  }

  // Bound queues OWN their backend's releases (§7.2): on capacity at X, X's
  // bound head is admitted before any unbound waiter may claim that slot.
  // Head-of-queue (no barging) is part of the admission predicate: only the
  // head may advance, and it advances repeatedly while admissible.
  for (Backend* b : reg_.all()) {
    for (;;) {
      TicketId tid = 0;
      Ticket* h = head_locked(true, b->id, &tid);
      if (!h) break;
      if (!b->healthy() || b->active >= b->cfg.slots) break;  // Wait keeps them
      if (excludes(h->exclude, b->id)) break;                 // blacklisted (§7.3)
      h->resolved = true;
      const std::string session = h->session;
      AdmitFn done = std::move(h->done);
      const BackendId slot = admit_locked(b, session, now);
      tickets_.erase(tid);
      if (sink_) sink_->emit(status::EvQueue{b->cfg.name, queued_for_locked(b->id)});
      out.push_back({std::move(done),
                     std::variant<Lease, Reject>{std::in_place_type<Lease>,
                                                 Lease{this, slot, session}}});
    }
  }

  // Global FIFO: strict head-only (§7.2) — re-runs §7.1 for the head each
  // pass; if the head has no candidate the whole queue waits (no barging).
  for (;;) {
    TicketId tid = 0;
    Ticket* h = head_locked(false, 0, &tid);
    if (!h) break;
    RouteRequest synth{SessionKey{h->session}, nullptr, {}, now, h->exclude,
                       {}};  // affinity {} : queued tickets re-decide cold
    TuneStamp gst;  // a re-decide IS a decision (M7.1 audit): it stamps too
    const bool audit = opts_.tune == util::TuneLevel::Measured;
    const BackendId best = best_locked(synth, 0, audit ? &gst : nullptr);
    if (!best) break;
    h->resolved = true;
    const std::string session = h->session;
    AdmitFn done = std::move(h->done);
    const BackendId slot = admit_locked(reg_.by_id(best), session, now);
    tickets_.erase(tid);
    if (sink_) sink_->emit(status::EvQueue{std::string{}, queued_total_locked()});
    out.push_back({std::move(done),
                   std::variant<Lease, Reject>{std::in_place_type<Lease>,
                                               Lease{this, slot, session,
                                                     std::move(gst)}}});
  }
}

TicketId Router::enqueue_locked(bool bound, BackendId backend,
                                const RouteRequest& req, util::Duration timeout,
                                AdmitFn done) {
  const TicketId id = ++next_ticket_;  // ONE counter across all queues (§7.2)
  Ticket t;
  t.id = id;
  t.bound = bound;
  t.backend = backend;
  t.session = req.session.id;
  t.exclude = req.exclude;
  t.timeout = timeout;
  t.enqueued = req.now;
  t.done = std::move(done);
  tickets_.emplace(id, std::move(t));
  if (sink_)
    sink_->emit(status::EvQueue{bound ? reg_.by_id(backend)->cfg.name : std::string{},
                                bound ? queued_for_locked(backend)
                                      : queued_total_locked()});
  return id;
}

bool Router::resolve_locked(TicketId id, Reject why, std::vector<Resolution>& out) {
  auto it = tickets_.find(id);
  if (it == tickets_.end() || it->second.resolved) return false;  // FIRST
  Ticket& t = it->second;                                         // RESOLVER WINS
  t.resolved = true;
  out.push_back({std::move(t.done), std::variant<Lease, Reject>{why}});
  const bool bound = t.bound;
  const BackendId backend = t.backend;
  tickets_.erase(it);
  if (sink_)
    sink_->emit(status::EvQueue{bound ? reg_.by_id(backend)->cfg.name : std::string{},
                                bound ? queued_for_locked(backend)
                                      : queued_total_locked()});
  return true;
}

void Router::flush(std::vector<Resolution>& out) {
  // Fires AFTER L3 is released (caller's contract). nullptr ResolutionSink ⇒
  // inline on the causing thread — the threaded law (§4.4); a poll build
  // injects reactor.post (core.md §1 ctor note).
  for (Resolution& r : out) {
    if (!r.fn) continue;
    if (resolution_) {
      // NOTE(M3): ResolutionSink::submit takes std::function<void()> (frozen)
      // — copyable callable ⇒ the move-only Lease outcome is boxed in a
      // shared_ptr; the fn runs exactly once per submit by the sink contract.
      AdmitFn fn = std::move(r.fn);
      auto box = std::make_shared<std::variant<Lease, Reject>>(std::move(r.outcome));
      resolution_->submit([fn = std::move(fn), box]() mutable {
        fn(std::move(*box));
      });
    } else {
      r.fn(std::move(r.outcome));
    }
  }
  out.clear();
}

std::variant<Lease, TicketId, Reject> Router::try_acquire(const RouteRequest& req,
                                                          util::Duration timeout,
                                                          AdmitFn done) {
  std::unique_lock<std::mutex> lk(mtx_);
  seen(req.now);
  if (shutdown_) return Reject::Shutdown;  // latched (begin_shutdown)
  // Ticket join is a wake source (§7.2): run the pass FIRST (grace releases
  // expired all-down waiters; heads advance before any newcomer — fairness).
  // NOTE(M3): try_acquire carries the clock the poll build's timer lacks, so
  // it doubles as the grace-evaluation seam for the shared tests (§7.4).
  std::vector<Resolution> out;
  run_pass(req.now, out);
  // Local result; flushed only after L3 drops below. (Placeholder outcome is
  // overwritten on every path — Lease is not default-constructible.)
  std::variant<Lease, TicketId, Reject> result{Reject::Shutdown};
  // At-enqueue all-down → immediate reject (§7.4 "new requests → 503
  // immediately"); Unknown-everywhere counts the same (never a candidate).
  if (!any_healthy_locked()) {
    result = Reject::NoHealthyBackend;
  } else {
    // M6d: ONE resolution feeds both the binding decision and the scoring
    // annotation. The load tier reads hit bytes; the static/speed tiers
    // ignore req.affinity entirely, so the stamp is behavior-neutral there.
    AffinityInfo info = policy_.affinity_info(req);  // nests index lock
    Backend* tb = reg_.by_id(info.backend);  // 0 → nullptr: "none" sentinel
    if (tb && excludes(req.exclude, tb->id)) {
      tb = nullptr;  // NOTE(M3): retry-blacklisted affinity target behaves as
                     // unbound (on_health(false) evicted its bindings anyway).
      info = {};     // …and its hit must not price the spill candidates
    }
    // Scoring view: hit bytes only when a real hit backs the candidate set.
    RouteRequest scored = req;
    scored.affinity = info;
    if (info.backend != 0 && info.hit_depth > 0 && req.digest != nullptr)
      scored.affinity.hit_bytes =
          hit_bytes_for(*req.digest, info.hit_depth, opts_.prefix_block);
    if (tb) {
      if (tb->healthy() && tb->active < tb->cfg.slots) {
        // M7 migration veto (§7.1 migration note, decision #39): affinity
        // outranks scoring HERE — the ONE seam is the policy's veto. The
        // default policy returns `bound` untouched; only MeasuredPolicy
        // sustainedly vetoes. queued_hint is stamped for the scoring pass
        // exactly as best_locked does (same L3, same safety argument —
        // the projection has no other reader).
        BackendId target = tb->id;
        TuneStamp mst;  // set only when the VETO moves the session
        if (opts_.migrate_margin > 1.0) {
          for (Backend* b : reg_.all()) b->queued_hint = queued_for_locked(b->id);
          const BackendId mig =
              policy_.migration_target(scored, reg_.all(), tb->id);
          if (mig != tb->id) {
            const Backend* m = reg_.by_id(mig);
            if (m != nullptr && m->healthy() && m->active < m->cfg.slots &&
                !excludes(req.exclude, mig)) {
              target = mig;  // re-validated: a veto never bypasses §7.1's
              // A MIGRATION IS A DECISION (M7.1 audit, decision #40): the
              // fact goes on the bus, the stamp goes on the Lease. The
              // ratio is the same arithmetic the veto compared — score is
              // pure (core.md §2), so re-scoring here, at the same L3 with
              // the same request, re-derives the numbers that fired it.
              const double s_mig = policy_.score(*m, scored);
              const double s_bound = policy_.score(*tb, scored);
              mst.via = policy_.price_source(*m, m->active + 1);
              if (mst.via > 0 && s_mig > 0.0 && s_bound > 0.0) {
                mst.price = s_mig;
                mst.ratio = s_mig / s_bound;
                mst.runner = tb->id;
                mst.runner_name = tb->cfg.name;
              }
              if (sink_)
                sink_->emit(status::EvTuneMigrate{
                    std::string(req.session.id), tb->cfg.name, m->cfg.name,
                    mst.ratio});
            }
          }
        }
        // A KEEP IS A PRICED ADMIT, not a decision (M7.1 audit, decision #40,
        // extended): affinity outranks scoring here, so nothing was CHOSEN —
        // but a session admitted to the box it is bound to is still BILLED at
        // that box's current score, and an audit that records nothing for it
        // cannot price the largest share of a prefix-caching fleet's traffic
        // (a prefix-bound workload makes this the ordinary path, not the rare
        // one). One score of the kept box — the same pure call the veto above
        // makes at the same L3 with the same request — plus a flag saying no
        // competition happened, and the row becomes readable: `price` means
        // what a choice's `price` means and `via` names where the rate came
        // from, while there is deliberately NO runner-up and no baseline,
        // because a keep compared nothing. Guarded by `target == tb->id` so it
        // cannot fire on the veto path (which has a rival and a ratio), and by
        // a positive score so a candidate the policy refuses never gets a
        // price it was not charged.
        if (target == tb->id && mst.via == 0 &&
            opts_.tune == util::TuneLevel::Measured) {
          const double s_keep = policy_.score(*tb, scored);
          mst.via = policy_.price_source(*tb, tb->active + 1);
          if (mst.via > 0 && s_keep > 0.0) {
            mst.price = s_keep;
            mst.keep = true;
          } else {
            mst.via = 0;  // unpriced ⇒ unstamped: no half-record reaches the bus
          }
        }
        result = std::variant<Lease, TicketId, Reject>{
            std::in_place_type<Lease>,
            Lease{this, admit_locked(reg_.by_id(target), req.session.id, req.now),
                  std::string(req.session.id), std::move(mst)}};
      } else switch (opts_.bound_full_policy) {
        case util::BoundFullPolicy::Reject:
          result = Reject::BoundFull;  // 3rd + final legal at-enqueue Reject
          break;                         // (§7.2); `done` NOT called
        case util::BoundFullPolicy::Spill: {
          // M6e: the spill candidates are priced by the cache tier WITHOUT
          // the binary penalty (arithmetic_covers) — this request was
          // evicted by capacity, it is not contesting anyone's reservation.
          scored.bound_overflow = true;
          TuneStamp sst;
          const bool audit = opts_.tune == util::TuneLevel::Measured;
          const BackendId best = best_locked(scored, tb->id, audit ? &sst : nullptr);  // §7.1 minus
          if (best)  // the bound backend…
            result = std::variant<Lease, TicketId, Reject>{
                std::in_place_type<Lease>,
                Lease{this, admit_locked(reg_.by_id(best), req.session.id,
                                         req.now), std::string(req.session.id),
                      std::move(sst)}};
          else  // …no candidate → GLOBAL FIFO, never Reject (§7.2/core.md §2).
            result = enqueue_locked(false, 0, req, timeout, std::move(done));
          break;
        }
        case util::BoundFullPolicy::Wait:
          // Full OR unhealthy: Wait waits (no silent spill, core.md §2); the
          // ticket times out via expire_ticket (§7.3 "logged loudly").
          result = enqueue_locked(true, tb->id, req, timeout, std::move(done));
          break;
      }
    } else {
      TuneStamp fst;
      const bool audit = opts_.tune == util::TuneLevel::Measured;
      const BackendId best = best_locked(scored, 0, audit ? &fst : nullptr);
      if (best)
        result = std::variant<Lease, TicketId, Reject>{
            std::in_place_type<Lease>,
            Lease{this, admit_locked(reg_.by_id(best), req.session.id, req.now),
                  std::string(req.session.id), std::move(fst)}};
      else
        // NOTE(M3): at-enqueue NoHealthyBackend is reserved for literally-no-
        // healthy-backend (§7.4 503 law); healthy-but-all-full OR all-excluded
        // tickets land in the global FIFO (§7.2 "Unbound, no candidates:
        // single global FIFO"), bounded by expire_ticket / all-down grace.
        result = enqueue_locked(false, 0, req, timeout, std::move(done));
    }
  }
  lk.unlock();
  flush(out);
  return result;
}

void Router::release_locked(BackendId id, util::TimePoint now,
                            const std::string* session) {
  Backend* b = reg_.by_id(id);
  if (b && b->active > 0) {
    b->active -= 1;
    // Cache-complete refresh (§7.1): the window RESTARTS at completion and
    // "on release warm_holder = session". The Lease dtor passes the releasing
    // session; the frozen public release(BackendId, TimePoint) cannot know it
    // (nullptr → holder stays as-admitted, which IS the last session on np=1).
    // If a health cycle cleared the holder, public release leaves it cleared
    // (cold rejoin); an attributed Lease release re-claims it honestly (the
    // cache just finished loading that session's context) — but only while
    // the backend is healthy: a release following an on_health(DOWN) of a
    // transport-failed forward ends NO completed cache (§7.4: bindings and
    // warm state die with the backend; resurrecting warm_holder there
    // contradicts the down-branch reset and the §5.3 gauge).
    if (session != nullptr && b->healthy()) b->warm_holder = *session;
    if (b->healthy()) b->warm_since = now;
    // Retire the OLDEST acquisition record for this backend (leases of one
    // backend are interchangeable for the age gauge; the releasing Lease is
    // picked by session first when attributable).
    auto oldest = lease_times_.end();
    for (auto it = lease_times_.begin(); it != lease_times_.end(); ++it) {
      if (it->second.backend != id) continue;
      if (oldest == lease_times_.end() || it->first < oldest->first) oldest = it;
    }
    if (oldest != lease_times_.end()) lease_times_.erase(oldest);
  }
}

void Router::release(BackendId id, util::TimePoint now) {
  std::unique_lock<std::mutex> lk(mtx_);
  seen(now);
  release_locked(id, now, nullptr);
  std::vector<Resolution> out;
  run_pass(now, out);
  lk.unlock();
  flush(out);
}

void Router::lease_release(BackendId id, const std::string& session) {
  std::unique_lock<std::mutex> lk(mtx_);
  const util::TimePoint now = last_now_;  // NOTE(M3): clock seam (router.hpp)
  release_locked(id, now, &session);
  std::vector<Resolution> out;
  run_pass(now, out);
  lk.unlock();
  flush(out);
}

void Router::expire_ticket(TicketId id) {
  std::unique_lock<std::mutex> lk(mtx_);
  auto it = tickets_.find(id);
  if (it == tickets_.end() || it->second.resolved) return;  // no-op (idempotent)
  const Ticket& t = it->second;
  // waited: expire_ticket carries no clock (frozen signature); the recorded
  // ticket timeout IS the elapsed window it fired on (NOTE(M3)).
  if (sink_)
    sink_->emit(status::EvQueueTimeout{t.session,
                                       t.bound ? reg_.by_id(t.backend)->cfg.name
                                               : std::string{},
                                       t.timeout});  // BEFORE its AdmitFn (§2)
  std::vector<Resolution> out;
  resolve_locked(id, Reject::QueueTimeout, out);
  run_pass(last_now_, out);  // head moved → next ticket may advance
  lk.unlock();
  flush(out);
}

void Router::cancel_ticket(TicketId id, Reject why) {
  std::unique_lock<std::mutex> lk(mtx_);
  std::vector<Resolution> out;
  if (!resolve_locked(id, why, out)) return;  // already resolved / unknown: no-op
  run_pass(last_now_, out);  // ticket leave is a wake source (§7.2)
  lk.unlock();
  flush(out);
}

void Router::begin_shutdown() {
  std::unique_lock<std::mutex> lk(mtx_);
  if (shutdown_) return;  // idempotent
  shutdown_ = true;
  std::vector<Resolution> out;
  std::vector<TicketId> ids;
  for (auto& [id, t] : tickets_)
    if (!t.resolved) ids.push_back(id);
  for (const TicketId id : ids) resolve_locked(id, Reject::Shutdown, out);
  run_pass(last_now_, out);  // law: every wake source runs one pass (no-op here)
  lk.unlock();
  flush(out);
}

void Router::on_health(BackendId id, bool ok, std::string err, util::TimePoint now) {
  std::unique_lock<std::mutex> lk(mtx_);
  seen(now);
  Backend* b = reg_.by_id(id);
  if (b) {
    if (ok) {
      if (b->health != HealthState::Healthy) {
        // Unknown→Healthy first probe / Unhealthy→Healthy REJOIN — cold: no
        // warm reservation, down_since cleared (§7.4).
        b->health = HealthState::Healthy;
        b->last_ok = now;
        b->down_since = util::TimePoint{};
        b->last_error.clear();
        b->warm_holder.reset();
        b->warm_since = util::TimePoint{};
        if (sink_) sink_->emit(status::EvBackendState{b->cfg.name, true, err});
      }
    } else {
      b->last_error = err;  // recorded even when already Unhealthy (§7.3)
      if (b->health != HealthState::Unhealthy) {
        const bool was_healthy = b->healthy();
        b->health = HealthState::Unhealthy;  // immediate, no failure counter (§7.4)
        b->down_since = now;
        b->warm_holder.reset();               // no penalty for a cold server (§7.4)
        b->warm_since = util::TimePoint{};
        if (sink_) sink_->emit(status::EvBackendState{b->cfg.name, false, err});
        if (was_healthy)  // bindings die with the caches (reason BackendDown,
          affinity_.evict_backend(id, now);  // refs included; emits + EvictSink)
      }
    }
  }
  std::vector<Resolution> out;
  run_pass(now, out);  // Spill re-decide + global re-score + all-down/grace
  lk.unlock();
  flush(out);
}

int Router::queued_total() const {
  std::lock_guard<std::mutex> g(mtx_);
  int n = 0;
  for (const auto& [id, t] : tickets_) {
    (void)id;
    if (!t.resolved) ++n;
  }
  return n;
}

int Router::queued_for(BackendId backend) const {
  std::lock_guard<std::mutex> g(mtx_);
  int n = 0;
  for (const auto& [id, t] : tickets_) {
    (void)id;
    if (!t.resolved && t.bound && t.backend == backend) ++n;
  }
  return n;
}

std::vector<Router::BackendStats> Router::snapshot(util::TimePoint now) const {
  std::lock_guard<std::mutex> g(mtx_);
  std::vector<BackendStats> out;
  for (const Backend* b : reg_.all()) {  // NOTE(M3): const span of the span
    BackendStats s;
    s.cfg = b->cfg;
    s.active = b->active;
    s.queued = 0;
    for (const auto& [id, t] : tickets_) {
      (void)id;
      if (!t.resolved && t.bound && t.backend == b->id) ++s.queued;
    }
    s.healthy = b->healthy();
    s.warm_holder = b->warm_holder.value_or(std::string{});
    s.last_error = b->last_error;
    s.last_used = b->last_used;
    s.down_since = b->down_since;
    s.oldest_lease_age_s = 0.0;  // 0 when active == 0 (§5.3)
    bool found = false;
    util::TimePoint oldest{};
    for (const auto& [t, rec] : lease_times_)  // oldest held lease on this one
      if (rec.backend == b->id && (!found || t < oldest)) {
        oldest = t;
        found = true;
      }
    if (found) s.oldest_lease_age_s = std::chrono::duration<double>(now - oldest).count();
    out.push_back(std::move(s));
  }
  return out;
}

double Router::queued_oldest_age(util::TimePoint now) const {
  std::lock_guard<std::mutex> g(mtx_);
  for (const auto& [id, t] : tickets_) {  // ticket order == arrival order
    (void)id;
    if (!t.resolved) return std::chrono::duration<double>(now - t.enqueued).count();
  }
  return 0.0;  // no waiters (NOTE(M5a): M3 returned a -1.0 sentinel trusting a
               // "<0 → 0" renderer map that never existed in status; §5.3
               // defines the /stats gauge as 0 when queue_depth == 0, so the
               // gauge itself returns 0 at the source and the C18 renderer
               // emits the pull verbatim)
}

}  // namespace llmp::core

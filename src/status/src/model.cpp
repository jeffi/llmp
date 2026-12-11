#include <llmp/status/model.hpp>

#include "status_internal.hpp"

#include <llmp/util/time.hpp>

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace llmp::status {
namespace {

// L4 held-set pin (llmp-spec §4.4 "DEBUG_LOCK_ORDER … held-set assertion
// that L4 is never held across a gauge callback"). Thread-local: set while
// this thread holds L4; snapshot() checks it immediately before invoking the
// pull-gauge callback — the only legal unlocked-call window. A violation is
// the AB-BA deadlock against emit() in progress; fail loud instead.
thread_local bool t_l4_held = false;

struct HeldGuard {
  HeldGuard() { t_l4_held = true; }
  ~HeldGuard() { t_l4_held = false; }
};

}  // namespace

void StatusModel::TpsEstimator::add(util::TimePoint t, uint64_t tokens) {
  samples.push_back(Sample{t, tokens});
  const auto cutoff = t - std::chrono::seconds(2);
  while (samples.size() > 2 && samples.front().t < cutoff) samples.pop_front();
  if (samples.size() > static_cast<size_t>(kLiveSamples)) samples.pop_front();
  if (samples.size() < 2) return;
  const auto& front = samples.front();
  const double dt = std::chrono::duration<double>(t - front.t).count();
  double rate = 0.0;
  if (dt > 0.0) {
    rate = (static_cast<double>(tokens) - static_cast<double>(front.tokens)) / dt;
    if (rate < 0.0) rate = 0.0;  // defensive: cumulative counters never shrink
  }
  // EWMA α = 0.3 (status.md §4). Warm start: the FIRST windowed rate is the
  // seed — constant rates read true after 2 samples instead of asymptoting
  // for minutes at the 1 s progress cadence (test_tps_estimator pins ±10%
  // at 3 simulated seconds; "approximation is explicitly acceptable" §4).
  if (est == 0.0) est = rate;
  else est += 0.3 * (rate - est);
  if (est < 0.0) est = 0.0;
}

// L4 — status::StatusModel::mtx_ (llmp-spec §4.4): leaf; protects Impl state
// and pull_gauges_. emit() copy-in under short hold + condvar notify inside
// the lock (status.md §4). snapshot() runs gauge callbacks BEFORE acquiring
// L4 and merges under it (never a callback under L4).
void StatusModel::emit(const StatusEvent& ev) {
  std::lock_guard<std::mutex> g(impl_.mtx);
  HeldGuard held;
  auto& s = impl_;
  // NOTE (judgment): the frozen emit() signature (events.hpp) carries no time
  // parameter and events have no timestamp field — arrival stamping via
  // util::now() here is the only channel. Doctrine #4 injection is honored
  // wherever the API injects time (snapshot/render take `now`).
  const util::TimePoint t = util::now();

  // Deliver to Views first (bounded ring, drop-oldest): a same-thread
  // emit→snapshot must not leave the event already aged out of the delivery
  // ring while its Record sits in `recent` (done-line double-suppression).
  s.events.push_back(IndexedEvent{s.seq_next, t, ev});
  s.seq_next += 1;
  if (s.events.size() > kEventRingCap) {
    s.events.pop_front();
    s.seq_dropped += 1;
  }

  std::visit(
      [&, t](auto&& e) {
        auto mirror_for =
            [&](const std::string& name) -> BackendMirror& {
          auto it = s.backends.find(name);
          if (it != s.backends.end()) return it->second;
          auto res = s.backends.emplace(name, BackendMirror{});
          res.first->second.name = name;
          return res.first->second;
        };
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, EvBackendState>) {
          auto& b = mirror_for(e.name);
          b.healthy = e.healthy;
          b.healthy_seen = true;
          if (e.healthy) {
            b.last_ok = t;
            b.last_down_since = util::TimePoint{};  // epoch if up (model.hpp)
            b.last_error.clear();
          } else {
            if (b.last_down_since == util::TimePoint{}) b.last_down_since = t;
            b.last_error = e.detail;  // "backend taddy-2 DOWN (connect refused)"
          }
        } else if constexpr (std::is_same_v<E, EvRequestStart>) {
          // NO `active += 1` here (#14). Start fires PER ATTEMPT and Done ONCE
          // (§7.3, pipeline.cpp "per-attempt Start"): a Start/Done increment
          // pair kept +1 for every request that retried, for the life of the
          // process, and when the retry chose another backend the residue
          // landed on the one that REFUSED the connect — a permanent busy slot
          // on a backend carrying no traffic. §7.3 makes that normal operation
          // rather than an incident corner: any transport failure before the
          // response head retries, which is exactly what a restarting or
          // wedging llama-server does. The event contract is untouched (§5.4
          // keeps Start per attempt — it is what makes a failover visible in
          // `live`); the DERIVATION is what changes, in snapshot()'s merge.
          auto& lr = s.live[e.session];  // Start replaces any stale entry
          lr.session = e.session;
          lr.backend = e.backend;
          lr.tokens = 0;
          lr.req_bytes = e.req_bytes;
          lr.stream = e.stream;  // v0.3 /stats live row: stream vs one-shot
          lr.kind = e.kind;
          lr.start = t;
          lr.last_progress = t;
          lr.tps = TpsEstimator{};
          // Concurrency, counted where it is CREATED and from the LIVE MAP
          // rather than the mirror's counter: the map is keyed by SESSION, so a
          // retry (Start per attempt, Done once — pipeline §7.3) is still one
          // request, and the peak means the same thing as the in_flight the
          // snapshot reports. Sampled at the transition because a high-water
          // mark that waited for a read would miss every burst that opened and
          // closed in between (v0.3 dashboard, §5.3 totals.peak_active). This
          // is also the reasoning that moved `active` itself to the same source
          // in v0.4.1 — the counter this comment was avoiding is the one #14
          // found drifting.
          int on_backend = 0;
          for (const auto& [who, lr_now] : s.live)
            if (lr_now.backend == e.backend) on_backend += 1;
          BackendMirror& bm = mirror_for(e.backend);
          if (static_cast<int64_t>(on_backend) > bm.totals.peak_active)
            bm.totals.peak_active = on_backend;
          const int64_t live_now = static_cast<int64_t>(s.live.size());
          if (live_now > s.fleet_peak_active) s.fleet_peak_active = live_now;
        } else if constexpr (std::is_same_v<E, EvRequestProgress>) {
          auto it = s.live.find(e.session);
          if (it == s.live.end()) {  // out-of-order tolerance (no Start → create)
            auto& lr = s.live[e.session];
            lr.session = e.session;
            lr.backend = e.backend;
            lr.start = t;
            lr.last_progress = t;
            it = s.live.find(e.session);
          }
          // Cumulative in, delta stored: the load meters want ARRIVALS, and a
          // token must be counted once — Done adds only what Progress had not
          // reached, so Progress→Done cannot double-feed.
          const uint64_t had = it->second.tokens;
          const uint64_t fresh = e.tokens > had ? e.tokens - had : 0;
          it->second.tokens = e.tokens;  // cumulative SSE events
          it->second.last_progress = t;
          it->second.tps.add(t, e.tokens);
          if (fresh > 0) {
            mirror_for(e.backend).rate.add(t, fresh);
            s.fleet_rate.add(t, fresh);
          }
        } else if constexpr (std::is_same_v<E, EvRequestDone>) {
          auto it = s.live.find(e.session);
          const util::TimePoint start =
              it != s.live.end() ? it->second.start : t - e.dur;  // Done-without-
          const uint64_t req_bytes =
              it != s.live.end() ? it->second.req_bytes : 0;  // Start-carried
          const uint64_t streamed =
              it != s.live.end() ? it->second.tokens : 0;
          if (it != s.live.end()) s.live.erase(it);               // Start creates
          auto& b = mirror_for(e.backend);                        // + closes an
          // ephemeral entry. And because `active` is DERIVED from `live`
          // (#14), that erase IS the decrement: nothing is left to keep in
          // step with events that arrive unpaired (§7.3 — Start per attempt,
          // Done once), so nothing can drift.
          // The rest of this request's tokens reached the load meters here: a
          // stream reports every event already (fresh == 0), a one-shot response
          // emits NO Progress at all and arrives whole.
          const uint64_t fresh = e.tokens > streamed ? e.tokens - streamed : 0;
          if (fresh > 0) {
            b.rate.add(t, fresh);
            s.fleet_rate.add(t, fresh);
          }
          // The ledger. Done is exactly one event per request (pipeline §7.3:
          // Start is per attempt, Done once), so these are COUNTS, not estimates.
          Totals& tot = b.totals;
          tot.requests += 1;
          tot.tokens_out += e.tokens;  // SSE events while streaming, the
                                       // backend's own tokens.count otherwise
          if (e.prompt_n >= 0) {       // -1 = the backend sent no timings, and a
            tot.requests_timed += 1;   // prompt count that was never reported is
            // The prompt the client SENT. llama.cpp's two counters are siblings,
            // not a part and a whole: prompt_n is what it EVALUATED this turn and
            // cache_n what it served from its own KV cache, so a warm turn reports
            // prompt_n = 0 (modules/perf.md §5, and test_perf_observations pins
            // that). Counting the prompt as prompt_n alone made a warm fleet
            // divide a big cache by a near-zero denominator — a 3243% hit rate.
            const uint64_t cached =
                e.cache_n > 0 ? static_cast<uint64_t>(e.cache_n) : 0;
            tot.tokens_in += static_cast<uint64_t>(e.prompt_n) + cached;
            tot.tokens_cached += cached;
          }
          if (e.ttft > util::Duration{0}) {  // head seen: the same instant the
            tot.head_n += 1;                 // completed table prints as ttft
            tot.head_sum_s += std::chrono::duration<double>(e.ttft).count();
          }
          if (e.tps > 0.0)
            b.tok_ewma =
                b.tok_ewma == 0.0 ? e.tps : b.tok_ewma + 0.3 * (e.tps - b.tok_ewma);
          Record r{};
          r.t_start = start;
          r.t_head = start + e.ttft;
          r.t_first_token = start + e.ttft;  // no separate first-token stamp in
          r.t_end = t;                       // EvRequestDone (C8); proxy-owned
          r.session = trunc8(e.session);     // Record owns TRUNCATED session
          r.backend = e.backend;             // (§5.3 + model.hpp); JSONL done
          r.req_bytes = req_bytes;           // carried via Start→live mirror
          r.resp_bytes = 0;                  // (Done has no req_bytes field);
          r.sse_events = e.tokens;           // resp_bytes arrives with an
                                             // additive Done field in M4
          r.status = e.status;               // field amendment in M4 (report)
          r.client_aborted = e.client_aborted;
          r.retried = e.retried;
          r.upstream_failed = e.upstream_failed;
          r.tps = e.tps;
          s.recent.push_back(r);  // ring 256, overwrites oldest (§4)
        } else if constexpr (std::is_same_v<E, EvQueue>) {
          if (e.backend.empty()) {  // "" = global FIFO (events.hpp)
            s.global_queue = e.depth;
            s.have_global_queue = true;
          } else {
            mirror_for(e.backend).queued = e.depth;
          }
        } else if constexpr (std::is_same_v<E, EvQueueTimeout>) {
          static_cast<void>(e);  // transient: delivery ring → console "timeout"
                                 // line / JSONL; no durable store (§4.4 hygiene)
        } else if constexpr (std::is_same_v<E, EvAlert>) {
          static_cast<void>(e);  // transient: "warn <code> <detail>" via ring
        } else if constexpr (std::is_same_v<E, EvSessionBound>) {
          auto& bd = s.bindings[e.session];
          bd.session = e.session;
          bd.backend = e.backend;
          bd.last_seen = t;
          while (s.bindings.size() > kBindingCap) {  // mirror ≤ --max-bindings
            auto lru = s.bindings.begin();           // (LRU drop-oldest; core
            for (auto it = s.bindings.begin(); it != s.bindings.end(); ++it)
              if (it->second.last_seen < lru->second.last_seen) lru = it;
            s.bindings.erase(lru);  // is the binding truth — gauge, C18)
          }
        } else if constexpr (std::is_same_v<E, EvSessionEvicted>) {
          s.bindings.erase(e.session);
        }
      },
      ev);
  // live map ≤ --max-clients (§4) — enforced after ANY insertion path
  // (Start, and Progress-without-Start's ephemeral create above).
  while (s.live.size() > kLiveCap) {
    auto oldest = s.live.begin();
    for (auto it = s.live.begin(); it != s.live.end(); ++it)
      if (it->second.start < oldest->second.start) oldest = it;
    s.live.erase(oldest);
  }
  detail::notify_view_wake(this);  // notify inside the lock (status.md §4)
}

StatusModel::Snapshot StatusModel::snapshot(util::TimePoint now) const {
  // 1) Pull gauges BEFORE acquiring L4 (llmp-spec §4.4 snapshot protocol;
  //    callbacks may take L1/L3). Held-set assertion: L4 must not be held on
  //    this thread across a gauge callback — the inversion is the AB-BA
  //    deadlock vs emit(), pinned by test_snapshot_vs_emit_deadlock.
  Snapshot s;
  s.clients_active = 0;
  s.queue_depth = -1;       // sentinels: gauge-owned values overwrite; the
  s.bindings_total = -1;    // merge below supplies model truth for the rest.
  s.queued_oldest_age_s = 0.0;
  std::function<void(Snapshot&)> gauges;
  {  // copy the callback out, invoke it unlocked (also immune to a setter
    std::lock_guard<std::mutex> g(impl_.mtx);  // racing the pull)
    gauges = pull_gauges_;
  }
  if (gauges) {
    // Permanent deadlock tripwire, NOT the §4.4 DEBUG_LOCK_ORDER held-set
    // assert (which is test-only/off-in-release). Invoking the gauge callback
    // while L4 is held is the AB-BA inversion vs emit(); a violation is an
    // uncorrectable logic bug that would WEDGE the whole process (ticker + all
    // status consumers), so a deterministic fast abort is strictly safer than
    // the deadlock. O(1) thread-local read, so it stays on in release.
    if (t_l4_held) std::abort();
    gauges(s);
  }

  // 2) Merge model state into the snapshot under L4 (§4.4).
  std::lock_guard<std::mutex> g(impl_.mtx);
  HeldGuard held;
  const auto& st = impl_;

  // Requests RUNNING on a backend, counted from the session-keyed `live` map
  // rather than mirrored from events (#14). The map is keyed by SESSION, so
  // the per-attempt Start of a retry (§7.3) re-binds one entry instead of
  // adding a second unit of "busy", and Done removes it exactly once. Same
  // precedent as totals.peak_active (EvRequestStart) and tps_now (below);
  // bounded work — the map is capped at kLiveCap.
  auto live_on = [&st](const std::string& name) {
    int n = 0;
    for (const auto& [who, lr] : st.live)
      if (lr.backend == name) n += 1;
    return n;
  };

  for (const auto& [name, m] : st.backends) {
    BackendSnap* bs = nullptr;
    for (auto& b : s.backends)
      if (b.name == name) { bs = &b; break; }
    if (bs == nullptr) {  // event-only backend: mirror supplies every field
      s.backends.emplace_back();
      bs = &s.backends.back();
      bs->name = name;
      bs->url = m.url;
      bs->slots = m.slots;
      bs->active = live_on(name);        // counted at the read, never accrued
      bs->queued = m.queued;             // gauge PUSH (absolute depth) — and so
      // self-correcting, which is the whole difference from `active`: a level
      // rewrites itself, a counter of unpaired events does not (§5.3).
      bs->warm_holder = m.warm_holder;
      bs->erase_count = 0;             // gauge pull (C18) — none supplied
      bs->oldest_lease_age_s = 0.0;    // gauge pull (C18) — none supplied
      bs->tps_now = 0.0;
    }  // gauge-owned entry keeps url/slots/active/queued/warm_holder/
    // erase_count/oldest_lease_age_s from C18 — and that is no precedence
    // contest over `active`, because the two now count the same thing: the
    // gauge reports the leases themselves (RAII, so it cannot leak), the
    // derivation above counts the sessions those leases belong to. Event-bus-
    // owned fields always win — health truth flows via C9 only:
    bs->healthy = m.healthy_seen ? m.healthy : false;  // Unknown → unhealthy
    bs->last_error = m.last_error;                     // (§7.4 not a candidate)
    bs->last_ok = m.last_ok;
    bs->last_down_since = m.last_down_since;
    bs->tok_per_s_ewma = m.tok_ewma;
    // Load and ledger (v0.3 dashboard). The windows are READ at `now`, which is
    // what makes them decay without a timer: a backend that stopped producing
    // an hour ago reads 0.001, not its last busy value — which is what a load
    // average is FOR, and why win15 rides along: it counts the last 15 seconds
    // and reads 0 on that same backend (aggregate.hpp).
    bs->rate = RateSnap{m.rate.smooth(now), m.rate.win(now), m.rate.m1(now),
                        m.rate.m5(now), m.rate.m15(now), m.rate.peak()};
    bs->totals = m.totals;
    s.fleet_totals += m.totals;
  }
  // The fleet's own meter, not a sum of the backends'. The AVERAGES would be
  // identical either way (an exponential kernel is linear — test_throughput
  // pins it); the PEAK is not, because the busiest second of the fleet is not
  // the busiest second of each backend at once.
  if (static_cast<int64_t>(st.fleet_peak_active) > s.fleet_totals.peak_active)
    s.fleet_totals.peak_active = st.fleet_peak_active;
  s.fleet_rate = RateSnap{st.fleet_rate.smooth(now), st.fleet_rate.win(now),
                          st.fleet_rate.m1(now), st.fleet_rate.m5(now),
                          st.fleet_rate.m15(now), st.fleet_rate.peak()};
  std::sort(s.backends.begin(), s.backends.end(),
            [](const BackendSnap& a, const BackendSnap& b) { return a.name < b.name; });

  s.live.clear();
  s.live.reserve(st.live.size());
  for (const auto& [session, lr] : st.live)
    s.live.push_back(LiveReq{lr.session, lr.backend, lr.tokens, lr.tps.est, lr.start,
                             lr.last_progress, lr.req_bytes, lr.stream, lr.kind});
  std::sort(s.live.begin(), s.live.end(),
            [](const LiveReq& a, const LiveReq& b) { return a.start < b.start; });
  for (auto& b : s.backends) {  // tps_now = sum of its live requests (§5.3)
    double sum = 0.0;
    for (const auto& lr : s.live)
      if (lr.backend == b.name) sum += lr.est_tps;
    b.tps_now = sum;
  }

  std::vector<BindingInfo> all;
  all.reserve(st.bindings.size());
  for (const auto& [session, bd] : st.bindings)
    all.push_back(BindingInfo{trunc8(session), bd.backend, bd.depth, bd.last_seen});
  std::sort(all.begin(), all.end(),
            [](const BindingInfo& a, const BindingInfo& b) { return a.last_seen > b.last_seen; });
  if (all.size() > kBindViewCap) all.resize(kBindViewCap);  // cap 64 (§2)
  s.bindings = std::move(all);
  if (s.bindings_total < 0)  // gauge (AffinityIndex::size, C18) wins when set
    s.bindings_total = static_cast<int>(st.bindings.size());

  s.in_flight = static_cast<int>(st.live.size());
  if (s.queue_depth < 0)  // gauge total wins; else global-FIFO mirror
    s.queue_depth = st.have_global_queue ? st.global_queue : 0;

  s.recent.clear();
  s.recent.reserve(st.recent.size());
  for (const auto& r : st.recent) s.recent.push_back(r);  // ring iterates
  std::reverse(s.recent.begin(), s.recent.end());         // newest first (§2)
  s.t = now;
  return s;
}

void StatusModel::set_pull_gauges(std::function<void(Snapshot&)> f) {
  std::lock_guard<std::mutex> g(impl_.mtx);
  pull_gauges_ = std::move(f);
}

std::vector<StatusModel::IndexedEvent> StatusModel::events_since(uint64_t seq) const {
  std::lock_guard<std::mutex> g(impl_.mtx);
  HeldGuard held;
  std::vector<IndexedEvent> out;
  const auto& q = impl_.events;
  if (q.empty()) return out;
  const uint64_t oldest = impl_.seq_dropped + 1;
  const uint64_t newest = impl_.seq_next - 1;
  uint64_t from = seq == 0 ? oldest : (seq + 1 > oldest ? seq + 1 : oldest);
  if (from > newest) return out;
  const size_t skip = static_cast<size_t>(from - oldest);
  if (skip >= q.size()) return out;
  out.reserve(q.size() - skip);
  for (size_t i = skip; i < q.size(); ++i) out.push_back(q[i]);
  return out;
}

uint64_t StatusModel::events_newest() const {
  std::lock_guard<std::mutex> g(impl_.mtx);
  HeldGuard held;
  return impl_.seq_next - 1;
}

}  // namespace llmp::status

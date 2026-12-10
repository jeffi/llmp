// HealthPoller — dual-cadence control-plane driver (llamacpp.md §2–§3,
// llmp-spec §7.4/§8). NO thread of its own: tick(now) is driven by the app's
// maintenance ticker, so scheduling is fake-clock testable. Probes run
// SERIAL on the calling thread, each on its own dedicated probe connection
// fully bounded by --probe-timeout (http::Client::probe); worst-case HOL on
// a wedged backend is one probe_timeout, never the 600 s request budget.
#include <llmp/llamacpp/adapter.hpp>

#include <string>
#include <utility>

#include <llmp/util/time.hpp>

namespace llmp::llamacpp {

namespace {
std::string ms_str(util::Duration d) { return std::to_string(d.count()) + "ms"; }
}  // namespace

HealthPoller::HealthPoller(std::vector<Adapter*>& adapters, core::Router& router,
                           ModelRegistry& models, const util::Options& opts)
    : adapters_(adapters), router_(router), models_(models), opts_(opts) {
  state_.resize(adapters.size());
}

status::StatusSink* HealthPoller::alert_sink() const {
  // NOTE(M4): the frozen HealthPoller ctor takes no StatusSink; the
  // per-adapter sinks (adapter.hpp NOTE(M4)) are the wired event path — the
  // first non-null one gets poller-level alerts.
  for (Adapter* a : adapters_) {
    if (a && a->sink_) return a->sink_;
  }
  return nullptr;
}

void HealthPoller::emit_alert(const char* code, const std::string& detail) {
  if (status::StatusSink* s = alert_sink()) {
    s->emit(status::EvAlert{code, util::LogLevel::Warn, detail});
  }
}

void HealthPoller::tick(util::TimePoint now) {
  if (opts_.health_interval == util::Duration{0}) {
    // --health-interval 0 disables probing; backends start Healthy (§7.4
    // trust mode) — exactly once, zero probe traffic.
    if (!trust_applied_) {
      trust_applied_ = true;
      for (size_t i = 0; i < adapters_.size(); ++i) {
        router_.on_health(core::BackendId(i + 1), true,
                          "trust mode: --health-interval 0 disables probing",
                          now);
      }
    }
    // KV polling is its own concern: turning health probes off must not turn the
    // slot panel off too (trust mode is a legitimate way to run a fleet).
    const auto trust_snap = router_.snapshot(now);
    if (slots_polling()) poll_slots(now, trust_snap);
    poll_props(now, trust_snap);
    if (metrics_polling()) poll_metrics(now, trust_snap);
    return;
  }

  // Wall-clock timing of the iteration is the ONE seam §3/§4 pin to real
  // time (the probe-isolation acceptance test drives real wedged sockets);
  // scheduling itself stays on the injected clock.
  const util::TimePoint t_start = util::now();
  bool any_failure = false;

  // Cadence follows the Router's health state machine (§7.4 "while
  // Unhealthy ... offline-probe-interval") — reading the snapshot also lets
  // request-path down-markings (§7.3) slow our probes without a second
  // state machine drifting here.
  const auto snap = router_.snapshot(now);

  for (size_t i = 0; i < adapters_.size(); ++i) {
    Adapter* a = adapters_[i];
    if (!a) continue;
    const core::BackendId bid = core::BackendId(i + 1);  // NOTE(M4): positional
    PerBackend& st = state_[i];

    const bool currently_healthy =
        i < snap.size() && snap[i].healthy;  // Unknown reads as not-healthy
    bool healthy_after = currently_healthy;
    const bool due = !st.probed_once || now >= st.next_due;
    if (due) {
      st.probed_once = true;
      std::string err;
      const bool ok = a->probe_health(now, err);
      router_.on_health(bid, ok, err, now);  // C14: probes feed routing ONLY
      if (!ok) any_failure = true;
      st.probe_at = now;
      healthy_after = ok;
      st.next_due =
          now + (ok ? opts_.health_interval : opts_.offline_probe_interval);
      // A backend that was not healthy and now is has RESTARTED as far as
      // llmp can see — its identity may have changed with it (new build, new
      // model, different -np). Spend the epoch's one /props fetch again. A
      // first-ever healthy probe re-arms the same flag harmlessly (it was
      // already open), so startup needs no special case.
      if (!currently_healthy && ok) st.props_fetched = false;
    } else if (!currently_healthy && st.probed_once) {
      // §7.4 "while Unhealthy": a down-mark from ANY source (our probe or
      // the request path §7.3) anchors the next probe at the SLOW cadence —
      // widening never happens later than an already-scheduled offline
      // anchor, so repeated ticks cannot push a due probe away (no starvation).
      const util::TimePoint anchor = st.probe_at + opts_.offline_probe_interval;
      if (anchor < st.next_due) st.next_due = anchor;
    }

    // Model refresh cadence: startup, then every health_interval * 4 (§3).
    // NOTE(M4): only for backends currently Healthy — a down backend's
    // refresh can only fail (same stale-document outcome, §3) and §4's dual
    // cadence pins that probes to a down backend stop beyond its offline
    // cadence; skipping also keeps the wedged-backend HOL bound at exactly
    // ONE probe_timeout per iteration (§3). The schedule is DEFERRED, not
    // consumed: recovery refreshes immediately, re-syncing the list.
    // A failing refresh (e.g. /v1/models 500 on a healthy backend) keeps
    // the previous document (registry is not touched).
    if (healthy_after && (!st.models_done || now >= st.next_models_due)) {
      st.models_done = true;
      st.next_models_due = now + opts_.health_interval * 4;
      std::string merr;
      if (auto ids = a->refresh_models(merr); ids.has_value()) {
        models_.update(bid, std::move(*ids));  // C15
      } else {
        util::log(util::LogLevel::Debug, "llamacpp",
                  "model refresh failed for backend " + std::to_string(bid) +
                      ": " + merr);
      }
    }
  }

  // Overrun alert (§3): an iteration that actually probed AND failed ran
  // past --health-interval → once per down→overrun transition; cleared when
  // a failing iteration FITS again (recovery). Iterations that probe nothing
  // or succeed entirely are NEUTRAL for the latch — otherwise a single
  // wedged backend would flap the latch between its own slow re-probes and
  // spam the alert, breaking the normative "exactly one per transition"
  // (§4 test_probe_isolation). Resolved ambiguity, reported.
  if (any_failure) {
    const util::Duration took =
        std::chrono::duration_cast<util::Duration>(util::now() - t_start);
    if (took > opts_.health_interval) {
      if (!overrun_latched_) {
        overrun_latched_ = true;
        emit_alert("probe_iteration_overrun",
                   "health-poll iteration took " + ms_str(took) +
                       " > --health-interval " + ms_str(opts_.health_interval) +
                       " (wedged backend?)");
      }
    } else {
      overrun_latched_ = false;
    }
  }

  // KV slot detail runs LAST and is measured OUTSIDE the latch above: it has its
  // own, faster cadence, and a slow /slots must not be able to announce that a
  // health probe is wedged when none is. It reads a FRESH snapshot rather than
  // `snap`, so a backend this tick just probed up is polled now instead of one
  // cadence from now.
  const auto post = router_.snapshot(now);
  if (slots_polling()) poll_slots(now, post);
  poll_props(now, post);
  if (metrics_polling()) poll_metrics(now, post);
}

void HealthPoller::poll_slots(util::TimePoint now,
                              const std::vector<core::Router::BackendStats>& probed) {
  // `probed` is the Router snapshot taken AFTER this tick's health work, not the
  // one that scheduled it: "is this backend worth a /slots read" is a question
  // about now. Reading the old snapshot would mean a backend that just came back
  // shows a KV panel one cadence late, and one that just went down gets polled
  // once more than it should.
  for (size_t i = 0; i < adapters_.size(); ++i) {
    Adapter* a = adapters_[i];
    if (!a) continue;
    PerBackend& st = state_[i];
    if (st.slots_unsupported) continue;  // 501 once is enough, forever
    if (now < st.next_slots_due) continue;

    // A down backend has nothing worth reading and its /slots can only fail
    // (costing a probe_timeout of this thread's serial budget for information
    // the panel would then have to explain away). The schedule is DEFERRED, not
    // consumed: the interval starts when we next look, and the last good read
    // stays cached so its age grows — which is the truth — while the panel
    // hides it.
    if (i >= probed.size() || !probed[i].healthy) {
      st.next_slots_due = now + opts_.ui_slots_interval;
      continue;
    }
    st.next_slots_due = now + opts_.ui_slots_interval;

    const std::string name = i < opts_.backends.size() ? opts_.backends[i].name
                                                       : std::string();
    std::vector<SlotInfo> rows;
    std::string err;
    SlotsCache::Entry e;
    e.at = now;
    switch (a->read_slots(rows, err)) {
      case Adapter::SlotsRead::Ok: {
        e.state = SlotsCache::State::Ok;
        e.rows.reserve(rows.size());
        for (const SlotInfo& s : rows) {
          SlotsCache::Slot out;
          out.id = s.id;
          out.state = s.state;
          out.n_ctx = s.n_ctx;
          out.n_prompt = s.n_prompt;
          out.n_cache = s.n_cache;
          out.n_predict = s.n_predict;
          out.cache_prompt = s.cache_prompt;
          out.prefill_only = s.prefill_only;
          e.rows.push_back(std::move(out));
        }
        break;
      }
      case Adapter::SlotsRead::Unsupported:
        // Not an error state: llama-server built without slot reporting (or
        // older than the endpoint). Latch it so the panel stops waiting, and
        // say why in the one place an operator will look.
        st.slots_unsupported = true;
        e.state = SlotsCache::State::Unsupported;
        e.note = err.empty() ? "backend has no /slots endpoint" : err;
        break;
      case Adapter::SlotsRead::Failed:
        // Keep the rows a previous poll produced: a panel that blanks out on a
        // single timeout looks like the cache was flushed. The state says it is
        // stale, the note says what failed.
        e.state = SlotsCache::State::Unavailable;
        e.note = err;
        if (const SlotsCache::Entry prev = slots_->get(name);
            prev.state == SlotsCache::State::Ok) {
          e.rows = prev.rows;
          e.at = prev.at;
        }
        break;
    }
    slots_->put(name, std::move(e));
  }
}

void HealthPoller::poll_props(
    util::TimePoint now,
    const std::vector<core::Router::BackendStats>& probed) {
  // No cache handed out: identity is not wanted (every pre-v0.4 caller, and
  // any wiring that does not surface it). Nothing is fetched.
  if (!props_) return;
  for (size_t i = 0; i < adapters_.size(); ++i) {
    Adapter* a = adapters_[i];
    if (!a) continue;
    PerBackend& st = state_[i];
    if (st.props_fetched) continue;  // one fetch per healthy epoch, ever

    // A down backend's /props can only fail, and it has not earned a fetch
    // anyway — the epoch starts when it is next Healthy. DEFERRED, not
    // consumed: props_fetched stays false so the recovery fetch still runs.
    if (i >= probed.size() || !probed[i].healthy) continue;

    // From here the fetch is due and this pass pays it — including when it
    // fails. A backend that answers 500 to a GET is a fact about this epoch;
    // re-fetching every tick would hammer a wedged endpoint for identity that
    // is not there, so the retry waits for the next down→up.
    st.props_fetched = true;

    const std::string name = i < opts_.backends.size() ? opts_.backends[i].name
                                                       : std::string();
    Props p;
    std::string err;
    PropsCache::Entry e;
    switch (a->read_props(p, err)) {
      case Adapter::PropsRead::Ok:
        e.state = PropsCache::State::Ok;
        e.at = now;
        e.props = std::move(p);
        break;
      case Adapter::PropsRead::Unsupported:
        // A server with no /props is a fact about the backend, not an error:
        // the panel says so, and the adapter has latched it so nothing asks
        // again. No `at` — there was no read to date.
        e.state = PropsCache::State::Unsupported;
        e.note = err.empty() ? "backend has no /props endpoint" : err;
        break;
      case Adapter::PropsRead::Failed:
        // Keep the last good read (SlotsCache's rule): the identity did not
        // stop existing because one fetch failed, and "which build is this"
        // is worth answering from the previous answer plus its real age.
        e.state = PropsCache::State::Unavailable;
        e.note = err;
        if (const PropsCache::Entry prev = props_->get(name);
            prev.state == PropsCache::State::Ok) {
          e.props = prev.props;
          e.at = prev.at;
        }
        break;
    }

    // The one number here that the config can get wrong quietly: a backend
    // started with more slots than the config grants (or fewer). Every busy-
    // bar denominator on the dashboard follows the CONFIG slots, so a
    // disagreement is a real operator-facing surprise, not a curiosity.
    // Emit ONCE per transition into disagreement; a corrected config or a
    // restarted backend that agrees clears the latch silently.
    if (e.props.total_slots >= 0 && i < opts_.backends.size()) {
      const int configured = opts_.backends[i].slots;
      const bool mismatch =
          configured > 0 && e.props.total_slots != static_cast<int64_t>(configured);
      if (mismatch && !st.slot_mismatch_latched) {
        st.slot_mismatch_latched = true;
        emit_alert("slot_count_mismatch",
                   name + ": backend reports total_slots=" +
                       std::to_string(e.props.total_slots) +
                       " but config says slots=" + std::to_string(configured) +
                       " (busy-bar denominators follow the config)");
      } else if (!mismatch) {
        st.slot_mismatch_latched = false;
      }
    }
    props_->put(name, std::move(e));
  }
}

void HealthPoller::poll_metrics(
    util::TimePoint now,
    const std::vector<core::Router::BackendStats>& probed) {
  // The slots cadence, not the props one: these are instantaneous values, so
  // freshness IS the value and --ui-backend-metrics-interval is what the
  // bytes pay for. (Callers with the flag off or no cache handed out are
  // gated by metrics_polling() before this is ever reached.)
  for (size_t i = 0; i < adapters_.size(); ++i) {
    Adapter* a = adapters_[i];
    if (!a) continue;
    PerBackend& st = state_[i];
    if (st.metrics_unsupported) continue;  // "no JSON metrics here": once is enough
    if (now < st.next_metrics_due) continue;

    // Down backends are DEFERRED, not polled: a stdlib server that is down
    // fails the connect and costs the serial probe budget for a row the panel
    // explains away anyway. The last good read stays and ages — the truth —
    // and polling resumes the interval after the backend is Healthy again.
    if (i >= probed.size() || !probed[i].healthy) {
      st.next_metrics_due = now + opts_.ui_backend_metrics_interval;
      continue;
    }
    st.next_metrics_due = now + opts_.ui_backend_metrics_interval;

    const std::string name = i < opts_.backends.size() ? opts_.backends[i].name
                                                       : std::string();
    BeMetrics m;
    std::string err;
    MetricsCache::Entry e;
    e.at = now;
    switch (a->read_metrics(m, err)) {
      case Adapter::MetricsRead::Ok:
        e.state = MetricsCache::State::Ok;
        e.metrics = std::move(m);
        break;
      case Adapter::MetricsRead::Unsupported:
        st.metrics_unsupported = true;
        e.state = MetricsCache::State::Unsupported;
        e.note = err.empty() ? "backend has no JSON /metrics endpoint" : err;
        break;
      case Adapter::MetricsRead::Failed:
        // Keep the last good read with its real age (SlotsCache's rule): a
        // scoreboard that blanks on one timeout reads like the backend
        // restarted, which is a different and much louder event.
        e.state = MetricsCache::State::Unavailable;
        e.note = err;
        if (const MetricsCache::Entry prev = metrics_->get(name);
            prev.state == MetricsCache::State::Ok) {
          e.metrics = prev.metrics;
          e.at = prev.at;
        }
        break;
    }
    metrics_->put(name, std::move(e));
  }
}

}  // namespace llmp::llamacpp

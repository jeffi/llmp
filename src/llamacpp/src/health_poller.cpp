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
}

}  // namespace llmp::llamacpp

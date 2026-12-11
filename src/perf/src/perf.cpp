// PerfModel — modules/perf.md §3. Pure logic, clock injected, ONE mutex
// (AffinityIndex discipline): see perf.hpp for the full contract.
#include <llmp/perf/perf.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

namespace llmp::perf {

namespace {

double round2(double v) { return std::round(v * 100.0) / 100.0; }

// alpha such that a stale value keeps weight 0.5 after `half_life_s`.
double alpha_for(util::Duration since_last, double half_life_s) {
  if (half_life_s <= 0.0) return 1.0;
  const double dt = static_cast<double>(since_last.count()) / 1000.0;
  if (dt <= 0.0) return 0.0;  // idempotent redelivery: same instant, no move
  return 1.0 - std::pow(0.5, dt / half_life_s);
}

double age_seconds(util::TimePoint last, util::TimePoint now) {
  if (last == util::TimePoint{}) return 0.0;
  const double s = std::chrono::duration<double>(now - last).count();
  return s > 0.0 ? s : 0.0;
}

// ---- measured tier constants (perf.md §3, llmp-spec §7.1, decision #39) ------
const double kLn2 = 0.69314718055994530942;  // ln 2
const double kPriorVar = kLn2 * kLn2;        // prior σ_ln = ln 2: "factor-2 sure"
const double kProcessQ = kPriorVar / 1800.0;  // random-walk variance per SECOND
                                              // of silence (30 min to double
                                              // uncertainty once)
const double kRBase = std::log(1.4) * std::log(1.4);  // ln(1.4)²: the spread
                                              // ONE decode sample can
                                              // honestly claim (run-to-run)
const double kTrustHi = 5.0;  // trust gate: n_eff = (ln 2)²/s2 ≥ 5 …
const double kTrustLo = 3.0;  // … Schmitt: once trusted, holds to 3 (a flip
                              // per sample at the boundary would thrash
                              // placement — perf.md §3)
const double kTrustAgeS = 300.0;  // last observation older ⇒ demote NOW: a
                                  // fleet that stopped talking is not trusted
                                  // on old news (probes re-open the gate)

// The frozen json::Value API has no array-append (json.md §1) — established
// doctrine (status/view.cpp, mockllama): compose via dump→concat→parse.
json::Value array_of(const std::vector<json::Value>& elems) {
  std::string text = "[";
  for (size_t i = 0; i < elems.size(); ++i) {
    if (i != 0) text += ',';
    text += json::dump(elems[i]);
  }
  text += ']';
  auto parsed = json::parse(text);
  if (auto* v = std::get_if<json::Value>(&parsed)) return std::move(*v);
  return json::Value::array();  // unreachable: dumps of Values always parse
}

}  // namespace

PerfModel::PerfModel(Config cfg) : cfg_(cfg) {}

void PerfModel::Ewma::update(double v, util::TimePoint now, const Config& c) {
  // Finiteness at the boundary (hardening pass): a non-finite v would poison
  // the blend forever (inf − inf = NaN, and NaN is sticky under any alpha).
  // Rejecting the sample WITHOUT counting it keeps the hot gate honest —
  // garbage can never make a bin trustworthy.
  if (!std::isfinite(v)) return;
  if (samples == 0) {
    slow = v;
    fast = v;
    last = now;
    samples = 1;
    return;
  }
  slow += alpha_for(std::chrono::duration_cast<util::Duration>(now - last),
                    c.half_life_s) * (v - slow);
  fast += alpha_for(std::chrono::duration_cast<util::Duration>(now - last),
                    c.fast_half_life_s) * (v - fast);
  last = now;
  ++samples;
}

void PerfModel::ingest(const std::string& backend, const Sample& s,
                       util::TimePoint now) {
  std::lock_guard<std::mutex> g(mtx_);
  State& st = states_[backend];
  if (st.bp.tps_by_k.empty()) {  // first sight: size the bin vector
    st.bp.name = backend;
    st.bp.tps_by_k.assign(static_cast<size_t>(cfg_.max_bins) + 1, Ewma{});
  }
  ++st.bp.requests;
  st.bp.last_update = now;

  if (s.tokens >= cfg_.min_stream_tokens && s.tps > 0.0) {
    // Concurrency attribution (perf.md §3): round-half-up mean of the two
    // observed active counts; whichever is unknown wins alone.
    int b = 1;
    if (s.k_admit > 0 && s.k_end > 0) b = (s.k_admit + s.k_end + 1) / 2;
    else if (s.k_admit > 0) b = s.k_admit;
    else if (s.k_end > 0) b = s.k_end;
    const int k = std::clamp(b, 1, cfg_.max_bins);
    // M7 O1 (§7.1): every binned observation ALSO informs the solo-rate
    // posterior — inverted to solo through the CURRENT curve (computed
    // before this sample moves any bin: no self-reference), with the 1/k
    // inversion paying an extra (ln 2)² of variance while the curve is
    // unverified. Fusing before the EWMA update keeps the bin path and its
    // counts exactly v0.4. OFF below --tune=measured: the lower tiers never
    // spend a cycle here and their snapshots never grow the key (freeze).
    if (cfg_.measured) {
      const Curve c = curve_locked(st);
      const double r = ratio_at(c, static_cast<double>(k));
      if (r > 0.0 && std::isfinite(r)) {
        const double z = std::log(s.tps) - std::log(r);
        const double var = kRBase + (k > 1 && !c.fitted ? kPriorVar : 0.0);
        fuse_locked(st, z, var, now);
      }
    }
    st.bp.tps_by_k[static_cast<size_t>(k)].update(s.tps, now, cfg_);
  }
  if (s.prompt_n > 0 && s.prompt_ms > 0.0) {
    // prompt_ms is parse-guarded finite+>0 — but ms/1000 can still UNDERFLOW
    // to 0.0 (upstream sending prompt_ms ≈ 1e-320), which would float-divide
    // by zero (UBSan float-divide-by-zero) and poison the EWMA with inf.
    // Guard the denominator; the update() finiteness gate is the backstop.
    const double sec = s.prompt_ms / 1000.0;
    if (sec > 0.0)
      st.bp.prefill.update(static_cast<double>(s.prompt_n) / sec, now, cfg_);
  }
  if (s.prompt_n >= 0 && s.cache_n >= 0) {
    const double sum = static_cast<double>(s.prompt_n) + static_cast<double>(s.cache_n);
    if (sum > 0.0)
      st.bp.cache_hit.update(static_cast<double>(s.cache_n) / sum, now, cfg_);
  }
  if (s.ttft_ms > 0.0) st.bp.ttft.update(s.ttft_ms, now, cfg_);
  if (s.tokens > 0)
    gen_tokens_.update(static_cast<double>(s.tokens), now, cfg_);
}

bool PerfModel::prefill_tps(const std::string& backend, double& out) const {
  std::lock_guard<std::mutex> g(mtx_);
  auto it = states_.find(backend);
  if (it == states_.end()) return false;
  const Ewma& e = it->second.bp.prefill;
  if (!e.hot(cfg_.min_samples) || e.slow <= 0.0) return false;
  out = e.slow;
  return true;
}

bool PerfModel::gen_tokens(double& out) const {
  std::lock_guard<std::mutex> g(mtx_);
  if (!gen_tokens_.hot(cfg_.min_samples) || gen_tokens_.slow <= 0.0)
    return false;
  out = gen_tokens_.slow;
  return true;
}

bool PerfModel::tps_at(const std::string& backend, int k, double& out) const {
  std::lock_guard<std::mutex> g(mtx_);
  auto it = states_.find(backend);
  if (it == states_.end() || k < 1 || k > cfg_.max_bins) return false;
  const Ewma& e = it->second.bp.tps_by_k[static_cast<size_t>(k)];
  if (!e.hot(cfg_.min_samples) || e.slow <= 0.0) return false;
  out = e.slow;
  return true;
}

// ------------------------------------------------------------- measured tier --
// (llmp-spec §7.1/§5.6, decision #39. All *_locked helpers run under mtx_;
// nothing here reads a clock — `now` arrives with every call.)

void PerfModel::set_measured_hint(const std::string& backend, double speed,
                                  const std::string& pool_class, int slots) {
  if (!cfg_.measured) return;  // tier gate (freeze doctrine): wiring below
                            // --tune=measured stores NOTHING

  std::lock_guard<std::mutex> g(mtx_);
  State& st = states_[backend];
  if (st.bp.name.empty()) st.bp.name = backend;  // curve pooling matches names
  if (std::isfinite(speed) && speed > 0.0) st.md.speed = speed;
  st.md.slots = slots > 0 ? slots : 1;  // the operator's knot (not fitted)
  if (!pool_class.empty()) st.md.cls = pool_class;  // never clears: the
                                                    // explicit hint outranks,
                                                    // set_measured_class owns
                                                    // assignment
}

void PerfModel::set_measured_class(const std::string& backend,
                                   const std::string& pool_class,
                                   bool pool_level) {
  if (!cfg_.measured) return;  // tier gate (see set_measured_hint)

  std::lock_guard<std::mutex> g(mtx_);
  State& st = states_[backend];
  if (st.bp.name.empty()) st.bp.name = backend;
  st.md.cls = pool_class;  // "" ⇒ alone (own hot bins still fit its own shape)
  st.md.pool_level = pool_level && !pool_class.empty();
}

void PerfModel::observe_activity(const std::string& backend, int active,
                                 util::TimePoint now) {
  if (!cfg_.measured) return;  // tier gate: no integrator below --tune=measured

  std::lock_guard<std::mutex> g(mtx_);
  State& st = states_[backend];
  Measured& md = st.md;
  const int a = active > 0 ? active : 0;
  if (!md.act_seen) {  // first gauge sight: start the integrator here
    md.act_seen = true;
    md.act_last = a;
    md.act_since = now;
    return;
  }
  const double dt = std::chrono::duration<double>(now - md.act_since).count();
  if (dt <= 0.0) return;  // idempotent redelivery at one instant: no move
  md.kbar_num += static_cast<double>(md.act_last) * dt;  // the OLD gauge value
  md.kbar_den += dt;                                     // covers the interval
  md.act_last = a;
  md.act_since = now;
}

void PerfModel::observe_scoreboard(const std::string& backend,
                                   int64_t output_tokens, double decode_ms,
                                   util::TimePoint now) {
  if (!cfg_.measured) return;  // tier gate: no baseline, no O2 fusion below
                            // --tune=measured

  std::lock_guard<std::mutex> g(mtx_);
  State& st = states_[backend];
  Measured& md = st.md;
  if (!md.sb_seen || output_tokens < md.sb_out || decode_ms < md.sb_dec_ms) {
    // First sight, or a counter DECREASE = backend restarted: the delta
    // against the old baseline is meaningless — re-baseline and move on,
    // NEVER emit a negative sample.
    md.sb_seen = true;
    md.sb_out = output_tokens;
    md.sb_dec_ms = decode_ms;
    md.kbar_num = md.kbar_den = 0.0;
    return;
  }
  const int64_t d_out = output_tokens - md.sb_out;
  const double d_dec = decode_ms - md.sb_dec_ms;
  if (d_out < 1 || !(d_dec > 0.0)) return;  // counters idle: baseline AND k̄
                                            // integrator keep running
  // k̄: llmp's own time-weighted active mean over the interval (O2's whole
  // point is that the operator's accounting, not the vendor's, attributes
  // the concurrency). No samples yet ⇒ fall back to the instantaneous gauge.
  const double kbar = md.kbar_den > 0.0 ? md.kbar_num / md.kbar_den
                                        : static_cast<double>(md.act_last);
  if (!(kbar >= 1.0)) {  // tokens moved with no attribution: DISCARD (the k
                         // is unobserved — same honesty doctrine as a probe
                         // racing a request), but advance the baseline.
    md.sb_out = output_tokens;
    md.sb_dec_ms = decode_ms;
    md.kbar_num = md.kbar_den = 0.0;
    return;
  }
  // The vendor counters count PER-SLOT seconds, so this is already a per-slot
  // decode rate: the curve ratio at k̄ inverts it to solo (no ÷k̄ — slots are
  // in the denominator of both sides and cancel).
  const double agg_tps = static_cast<double>(d_out) / (d_dec / 1000.0);
  const double r = ratio_at(curve_locked(st), kbar);
  const double solo = r > 0.0 ? agg_tps / r : 0.0;
  if (solo > 0.0 && std::isfinite(solo)) {
    // Token mass prices the observation: Δout tokens IS Δout samples' worth
    // of aggregate noise (perf.md §3: R = ln(1.4)² / max(1, Δout/64)).
    const double var =
        kRBase / std::max(1.0, static_cast<double>(d_out) / 64.0);
    fuse_locked(st, std::log(solo), var, now);
  }
  md.sb_out = output_tokens;
  md.sb_dec_ms = decode_ms;
  md.kbar_num = md.kbar_den = 0.0;
}

bool PerfModel::measured_rate(const std::string& backend, int k,
                              util::TimePoint now, double& tps,
                              double& sigma_log) const {
  if (!cfg_.measured) return false;  // tier gate: the posterior does not
                            // exist below --tune=measured

  if (k < 1) return false;
  std::lock_guard<std::mutex> g(mtx_);
  auto it = states_.find(backend);
  if (it == states_.end()) return false;
  double sig = 0.0;
  if (!trust_locked(it->second.md, now, &sig)) return false;
  const double r = ratio_at(curve_locked(it->second), static_cast<double>(k));
  const double level = std::exp(it->second.md.mu);
  if (!(r > 0.0) || !(level > 0.0) || !std::isfinite(level) || !std::isfinite(r))
    return false;
  tps = level * r;
  sigma_log = sig;
  return tps > 0.0 && std::isfinite(tps);
}

PerfModel::Curve PerfModel::curve_locked(const State& self) const {
  // Piecewise power law in log-log over the HOT bins, knot at the backend's
  // own slots=. Class members pool their points (perf.md §3: fingerprint or
  // explicit classes share the SHAPE) — but points from boxes of different
  // level would fit the level gap, not the curve, so every member's points
  // are divided by its own level first (posterior if it has one, else the
  // geometric mean of its own hot bins: an unmeasured sibling still brings
  // its shape).
  struct Pt {
    double x, y;
  };
  std::vector<Pt> left, right;  // k ≤ knot, k > knot
  Curve c;
  c.knot = self.md.slots > 0 ? static_cast<double>(self.md.slots) : 1.0;
  for (const auto& [name, st] : states_) {
    (void)name;
    const bool member = self.md.cls.empty()
                            ? (st.bp.name == self.bp.name)
                            : (st.md.cls == self.md.cls);
    if (!member || st.bp.tps_by_k.empty()) continue;
    double log_level = 0.0;
    size_t hot = 0;
    double sum = 0.0;
    for (int k = 1; k <= cfg_.max_bins; ++k) {
      const Ewma& e = st.bp.tps_by_k[static_cast<size_t>(k)];
      if (!e.hot(cfg_.min_samples) || e.slow <= 0.0) continue;
      sum += std::log(e.slow);
      ++hot;
    }
    if (hot == 0) continue;
    log_level = st.md.has_mu ? st.md.mu : sum / static_cast<double>(hot);
    for (int k = 1; k <= cfg_.max_bins; ++k) {
      const Ewma& e = st.bp.tps_by_k[static_cast<size_t>(k)];
      if (!e.hot(cfg_.min_samples) || e.slow <= 0.0) continue;
      const double x = std::log(static_cast<double>(k));
      const double y = std::log(e.slow) - log_level;
      (x <= std::log(c.knot) ? left : right)
          .push_back(Pt{x, std::isfinite(y) ? y : 0.0});
    }
  }
  auto slope = [](const std::vector<Pt>& v, double& a_out) -> bool {
    if (v.size() < 2) return false;  // no slope in log-log from one point
    double mx = 0.0, my = 0.0;
    for (const Pt& p : v) {
      mx += p.x;
      my += p.y;
    }
    mx /= static_cast<double>(v.size());
    my /= static_cast<double>(v.size());
    double num = 0.0, den = 0.0;
    for (const Pt& p : v) {
      num += (p.x - mx) * (p.y - my);
      den += (p.x - mx) * (p.x - mx);
    }
    if (den < 1e-12) return false;  // all at one k: x has no spread
    a_out = std::clamp(-(num / den), 0.0, 2.0);  // clamp: a steeper-than-1/k
                                                 // by-6 or faster-than-flat
                                                 // fit is noise, not physics
    return true;
  };
  const bool f1 = slope(left, c.a1);
  const bool f2 = slope(right, c.a2);
  if (f1 && !f2) c.a2 = c.a1;  // shape continues past an unpopulated knot
  c.fitted = f1 || f2;         // neither side fits ⇒ 1/k verbatim (a1=a2=1):
  return c;                    // the §7.1 cold prior IS the fallback
}

double PerfModel::ratio_at(const Curve& c, double k) {
  if (k <= 1.0) return 1.0;  // r(1) = 1 by definition (solo IS the level)
  if (k <= c.knot) return std::pow(k, -c.a1);
  return std::pow(c.knot, -c.a1) * std::pow(k / c.knot, -c.a2);
}

void PerfModel::fuse_locked(State& st, double z, double r,
                            util::TimePoint now) {
  Measured& md = st.md;
  // Garbage never poisons the belief (the Ewma::update doctrine, one floor
  // down): reject the observation, count nothing.
  if (!std::isfinite(z) || !(r > 0.0) || !std::isfinite(r)) return;
  if (!md.has_mu) {
    // Lazy prior: N(ln speed, (ln 2)²) from the operator hint, or — with an
    // explicit pool_level class — centered on the class level mean, the
    // sibling's answer where this box has never answered (§7.1: newcomers
    // start informed, not ignorant). Materialized at the FIRST observation,
    // so hint/class wiring order never races it.
    double prior = std::log(md.speed > 0.0 && std::isfinite(md.speed)
                                ? md.speed
                                : 1.0);
    if (md.pool_level && !md.cls.empty()) {
      double sum = 0.0;
      size_t n = 0;
      for (const auto& [name, s] : states_) {
        (void)name;
        if (s.md.has_mu && !s.md.cls.empty() && s.md.cls == md.cls) {
          sum += s.md.mu;
          ++n;
        }
      }
      if (n > 0) prior = sum / static_cast<double>(n);
    }
    md.mu = prior;
    md.s2 = kPriorVar;
    md.has_mu = true;
  } else {
    const double age =
        std::chrono::duration<double>(now - md.last_obs).count();
    if (age > 0.0) md.s2 += kProcessQ * age;  // random walk: silence regrows
  }
  const double gain = md.s2 / (md.s2 + r);
  md.mu += gain * (z - md.mu);
  md.s2 *= (1.0 - gain);
  if (!(md.s2 > 0.0)) md.s2 = 1e-12;  // never fully certain: gain must stay
                                      // positive for every future sample
  md.last_obs = now;
  if (kPriorVar / md.s2 >= kTrustHi) md.trusted_once = true;  // latch on writes
}

bool PerfModel::trust_locked(const Measured& md, util::TimePoint now,
                             double* sigma_out) const {
  if (!md.has_mu) return false;
  const double age = std::chrono::duration<double>(now - md.last_obs).count();
  if (!(age >= 0.0) || age > kTrustAgeS) return false;  // stale ⇒ demote NOW
  const double s2p = md.s2 + kProcessQ * age;           // projected, not stored
  const double n_eff = kPriorVar / s2p;                 // (reads stay pure)
  if (!(n_eff >= (md.trusted_once ? kTrustLo : kTrustHi))) return false;
  if (sigma_out != nullptr) *sigma_out = std::sqrt(s2p);
  return true;
}

namespace {

json::Value ewma_json(const PerfModel::Ewma& e, const char* key,
                      uint64_t min_samples) {
  json::Value o = json::Value::object();
  o["samples"] = json::Value(static_cast<int64_t>(e.samples));
  o[key] = json::Value(round2(e.samples > 0 ? e.slow : 0.0));
  o["hot"] = json::Value(e.samples >= min_samples);
  return o;
}

bool drift_of(const PerfModel::BackendPerf& bp, const PerfModel::Config& cfg) {
  // Drift is a REPORT (perf.md §3): hot bins only; recency dominates
  // automatically via half-life, so this flags, never resets.
  for (int k = 1; k <= cfg.max_bins; ++k) {
    const PerfModel::Ewma& e = bp.tps_by_k[static_cast<size_t>(k)];
    if (!e.hot(cfg.min_samples) || e.slow <= 0.0) continue;
    if (e.fast > e.slow * cfg.drift_ratio ||
        (e.fast > 0.0 && e.slow > e.fast * cfg.drift_ratio))
      return true;
  }
  return false;
}

}  // namespace

bool PerfModel::drift_suspect(const std::string& backend) const {
  std::lock_guard<std::mutex> g(mtx_);
  auto it = states_.find(backend);
  if (it == states_.end()) return false;
  return drift_of(it->second.bp, cfg_);
}

json::Value PerfModel::snapshot_json(util::TimePoint now) const {
  std::lock_guard<std::mutex> g(mtx_);
  std::vector<const State*> all;
  all.reserve(states_.size());
  for (const auto& [name, st] : states_) {
    (void)name;
    // A state that has seen neither a sample nor a posterior is wiring
    // residue (set_measured_hint pre-creates): invisible, exactly as before
    // the measured tier — the M6 snapshot output is unchanged for it.
    if (st.bp.tps_by_k.empty() && !st.md.has_mu) continue;
    all.push_back(&st);
  }
  std::sort(all.begin(), all.end(),
            [](const State* a, const State* b) { return a->bp.name < b->bp.name; });

  json::Value backends = json::Value::object();
  for (const State* st : all) {
    const BackendPerf& bp = st->bp;
    json::Value o = json::Value::object();
    o["requests"] = json::Value(static_cast<int64_t>(bp.requests));
    o["ttft_ms"] = json::Value(round2(bp.ttft.samples > 0 ? bp.ttft.slow : 0.0));
    o["age_s"] = json::Value(round2(age_seconds(bp.last_update, now)));
    o["drift_suspect"] = json::Value(drift_of(bp, cfg_));
    o["prefill"] = ewma_json(bp.prefill, "tps", cfg_.min_samples);
    o["cache_hit"] = ewma_json(bp.cache_hit, "ratio", cfg_.min_samples);
    std::vector<json::Value> bins;
    for (int k = 1; k <= cfg_.max_bins; ++k) {
      const Ewma& e = bp.tps_by_k[static_cast<size_t>(k)];
      if (e.samples == 0) continue;  // only lived bins (perf.md §4)
      json::Value b = json::Value::object();
      b["k"] = json::Value(static_cast<int64_t>(k));
      b["samples"] = json::Value(static_cast<int64_t>(e.samples));
      b["tps"] = json::Value(round2(e.slow));
      b["hot"] = json::Value(e.samples >= cfg_.min_samples);
      bins.push_back(std::move(b));
    }
    o["tps_by_k"] = array_of(bins);
    // Measured submodel (M7, §5.6): present once the backend has a belief.
    // n_eff/sigma are PROJECTED to `now` (age prices uncertainty — the same
    // projection measured_rate uses, so the dashboard and placement never
    // disagree about trust).
    if (st->md.has_mu) {
      const Measured& md = st->md;
      const double age = age_seconds(md.last_obs, now);
      const double s2p = md.s2 + kProcessQ * age;
      const double n_eff = s2p > 0.0 ? kPriorVar / s2p : 0.0;
      json::Value m = json::Value::object();
      m["level_tps"] = json::Value(round2(std::exp(md.mu)));
      m["sigma_log"] = json::Value(round2(std::sqrt(s2p)));
      m["n_eff"] = json::Value(round2(n_eff));
      m["trusted"] = json::Value(age <= kTrustAgeS &&
                                 n_eff >= (md.trusted_once ? kTrustLo : kTrustHi));
      const Curve c = curve_locked(*st);
      json::Value cu = json::Value::object();
      cu["alpha1"] = json::Value(round2(c.a1));
      cu["alpha2"] = json::Value(round2(c.a2));
      cu["fitted"] = json::Value(c.fitted);
      m["curve"] = std::move(cu);
      o["measured"] = std::move(m);
    }
    backends[bp.name] = std::move(o);
  }
  json::Value root = json::Value::object();
  root["backends"] = std::move(backends);
  // Deployment-wide generated-length EWMA (M6d tokens_est): root level like
  // `config`; carries its own age_s for the M6b round-trip (self-contained —
  // the backends entries' ages say nothing about it).
  {
    json::Value gen = ewma_json(gen_tokens_, "tokens", cfg_.min_samples);
    gen["age_s"] = json::Value(round2(age_seconds(gen_tokens_.last, now)));
    root["gen_tokens"] = std::move(gen);
  }
  json::Value cfg = json::Value::object();
  cfg["half_life_s"] = json::Value(cfg_.half_life_s);
  cfg["fast_half_life_s"] = json::Value(cfg_.fast_half_life_s);
  cfg["min_samples"] = json::Value(static_cast<int64_t>(cfg_.min_samples));
  cfg["min_stream_tokens"] = json::Value(static_cast<int64_t>(cfg_.min_stream_tokens));
  cfg["drift_ratio"] = json::Value(cfg_.drift_ratio);
  cfg["max_bins"] = json::Value(static_cast<int64_t>(cfg_.max_bins));
  root["config"] = std::move(cfg);
  return root;
}

bool PerfModel::load_json(const json::Value& v, util::TimePoint now,
                          util::Duration max_age) {
  // M6b contract: see perf.hpp — fresh model, whole-file semantics.
  if (!v.is_object() || !v.at("backends").is_object()) return false;
  std::lock_guard<std::mutex> g(mtx_);
  size_t loaded = 0;
  const double max_age_s = static_cast<double>(max_age.count()) / 1000.0;
  auto seed = [&](Ewma& e, const json::Value& src, const char* key, double age,
                  double discount) {
    if (!src.is_object()) return;
    const json::Value& n = src.at("samples");
    const json::Value& val = src.at(key);
    if (!n.is_int() || !val.is_number()) return;
    const int64_t raw = n.as_int(0);
    if (raw <= 0) return;
    if (!std::isfinite(val.as_double())) return;  // parse already rejects
    const auto kept = static_cast<uint64_t>(static_cast<double>(raw) * discount);
    if (kept == 0) return;
    e.slow = val.as_double();
    e.fast = e.slow;
    e.samples = kept;
    e.last = now - std::chrono::duration_cast<util::Duration>(
                       std::chrono::duration<double>(age));
    ++loaded;
  };
  // Optional root-level gen_tokens seed (M6d; absent in pre-M6d files).
  const json::Value& gv = v.at("gen_tokens");
  if (gv.is_object() && gv.at("age_s").is_number()) {
    const double gage = gv.at("age_s").as_double(-1.0);
    if (gage >= 0.0 && gage <= max_age_s)
      seed(gen_tokens_, gv, "tokens", gage, std::pow(0.5, gage / cfg_.half_life_s));
  }
  for (const auto& [name, b] : v.at("backends").items()) {
    if (!b.is_object() || !b.at("age_s").is_number()) return false;
    const double age = b.at("age_s").as_double(-1.0);
    if (age < 0.0 || age > max_age_s) continue;  // stale ⇒ ignore
    const double discount = std::pow(0.5, age / cfg_.half_life_s);
    State& st = states_[name];
    if (st.bp.tps_by_k.empty()) {
      st.bp.name = name;
      st.bp.tps_by_k.assign(static_cast<size_t>(cfg_.max_bins) + 1, Ewma{});
    }
    st.bp.last_update = now - std::chrono::duration_cast<util::Duration>(
                                  std::chrono::duration<double>(age));

    seed(st.bp.prefill, b.at("prefill"), "tps", age, discount);
    seed(st.bp.cache_hit, b.at("cache_hit"), "ratio", age, discount);
    if (b.at("tps_by_k").is_array()) {
      for (const auto& bin : b.at("tps_by_k").elems()) {
        if (!bin.is_object()) return false;
        const json::Value& kk = bin.at("k");
        if (!kk.is_int()) return false;
        const int64_t ki = kk.as_int(0);
        if (ki >= 1 && ki <= cfg_.max_bins)
          seed(st.bp.tps_by_k[static_cast<size_t>(ki)], bin, "tps", age, discount);
      }
    }
    const json::Value& req = b.at("requests");
    if (req.is_int() && req.as_int(0) > 0) {
      const auto r = static_cast<uint64_t>(req.as_int(0));
      if (r > st.bp.requests) st.bp.requests = r;
    }
    // Measured seed (M7; absent-key-tolerant — pre-M7 files read unchanged,
    // and a file with the key loads into a pre-M7 model as ignorable extra).
    // The snapshot's sigma_log is AGE-PROJECTED; the seed un-projects it back
    // to the stored s2 and lets reads re-project from last_obs (= now −
    // age_s), so the round-trip is exact instead of double-counting the age.
    const json::Value& m = b.at("measured");
    if (cfg_.measured && m.is_object()) {
      const json::Value& lv = m.at("level_tps");
      const json::Value& sg = m.at("sigma_log");
      if (lv.is_number() && lv.as_double(0.0) > 0.0 &&
          std::isfinite(lv.as_double()) && sg.is_number() &&
          sg.as_double(-1.0) >= 0.0 && std::isfinite(sg.as_double())) {
        st.md.has_mu = true;
        st.md.mu = std::log(lv.as_double());
        const double s = sg.as_double();
        st.md.s2 = std::max(1e-12, s * s - kProcessQ * age);
        st.md.last_obs = st.bp.last_update;  // same age_s as the backend entry
        st.md.trusted_once = m.at("trusted").is_bool() &&
                             m.at("trusted").as_bool(false);
        ++loaded;
      }
    }
  }
  return loaded > 0;
}

}  // namespace llmp::perf

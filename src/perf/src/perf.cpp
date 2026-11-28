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
  }
  return loaded > 0;
}

}  // namespace llmp::perf

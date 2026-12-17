// llmp — the binary. PURE ASSEMBLY (app-integration.md §1): options → logger →
// registry/affinity(+EvictSink)/policy/router → status model/views → one
// http::Client + Adapter per backend → ModelRegistry → HealthPoller → Pipeline
// → http::Server. NO policy/decision logic lives here: every routing, queueing
// and cache decision belongs to core/llamacpp/proxy. This file wires, sequences
// threads (§4.4 join order), prints the operator banner, and exits per §9.
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include <poll.h>

#include <llmp/core/affinity.hpp>
#include <llmp/core/backend.hpp>
#include <llmp/core/policy.hpp>
#include <llmp/core/router.hpp>
#include <llmp/http/client.hpp>
#include <llmp/http/server.hpp>
#include <llmp/json/json.hpp>
#include <llmp/llamacpp/adapter.hpp>
#include <llmp/perf/perf.hpp>
#include <llmp/proxy/pipeline.hpp>
#include <llmp/status/model.hpp>
#include <llmp/status/view.hpp>
#include <llmp/status/viewthread.hpp>
#include <llmp/util/argparse.hpp>
#include <llmp/util/log.hpp>
#include <llmp/util/random.hpp>
#include <llmp/util/options.hpp>
#include <llmp/util/signal.hpp>
#include <llmp/util/time.hpp>
#include <llmp/version.hpp>

namespace {

namespace core = llmp::core;
namespace http = llmp::http;
namespace json = llmp::json;
namespace llamacpp = llmp::llamacpp;
namespace perf = llmp::perf;
namespace proxy = llmp::proxy;
namespace status = llmp::status;
namespace util = llmp::util;

constexpr std::string_view kModule = "app";
constexpr int kEvictQueueCap = 256;  // llmp-spec §5.5 C10

// The /stats `slots_state` vocabulary (llmp-spec §5.3). Named here rather than
// in status so the cache's enum stays llamacpp's private business: the model
// carries a string precisely so it does not have to know who polls /slots.
const char* status_slots_state(llamacpp::SlotsCache::State st) {
  using S = llamacpp::SlotsCache::State;
  switch (st) {
    case S::Ok: return "ok";
    case S::Off: return "off";
    case S::Unsupported: return "unsupported";
    case S::Unavailable: return "unavailable";
    case S::Pending: return "pending";
  }
  return "pending";  // unreachable: every enumerator above is listed
}

// The /stats `props_state` vocabulary (llmp-spec §5.3, v0.4). Same ladder as
// slots_state minus "off": /props is fetched unconditionally (one static read
// per healthy epoch), so there is no flag that could be off.
const char* status_props_state(llamacpp::PropsCache::State st) {
  using S = llamacpp::PropsCache::State;
  switch (st) {
    case S::Ok: return "ok";
    case S::Unsupported: return "unsupported";
    case S::Unavailable: return "unavailable";
    case S::Pending: return "pending";
  }
  return "pending";  // unreachable: every enumerator above is listed
}

// The /stats `metrics_state` vocabulary (llmp-spec §5.3, v0.4). The full
// slots ladder: this read has a flag, so "off" is a renderable answer — the
// gauge pull only reaches this for flag-on builds.
const char* status_metrics_state(llamacpp::MetricsCache::State st) {
  using S = llamacpp::MetricsCache::State;
  switch (st) {
    case S::Ok: return "ok";
    case S::Off: return "off";
    case S::Unsupported: return "unsupported";
    case S::Unavailable: return "unavailable";
    case S::Pending: return "pending";
  }
  return "pending";  // unreachable: every enumerator above is listed
}

std::string dur_str(util::Duration d) {
  if (util::is_indefinite(d)) return "inf";
  const double secs = static_cast<double>(d.count()) / 1000.0;
  char buf[48];
  std::snprintf(buf, sizeof buf, "%gs", secs);
  return std::string(buf);
}

// ------------------------------------------------------------- EvictSink ----
// App-owned bounded notice queue (llmp-spec §5.5 C10, §4.4 L6): the
// AffinityIndex pushes here (possibly under L3); the maintenance ticker drains
// it. Overflow drops the oldest notice and raises EvAlert{evict_queue_overflow}
// (legal L6 → L4 nesting).
class EvictQueue {
 public:
  explicit EvictQueue(status::StatusModel& model) : model_(&model) {}

  void push(core::EvictNotice notice) {  // non-blocking contract
    std::lock_guard<std::mutex> g(mtx_);
    if (queue_.size() >= static_cast<size_t>(kEvictQueueCap)) {
      queue_.pop_front();
      model_->emit(status::EvAlert{
          "evict_queue_overflow", util::LogLevel::Warn,
          "evict notice queue full (cap " + std::to_string(kEvictQueueCap) +
              "); dropped oldest eviction notice"});
    }
    queue_.push_back(std::move(notice));
  }

  std::deque<core::EvictNotice> drain() {
    std::lock_guard<std::mutex> g(mtx_);
    std::deque<core::EvictNotice> out;
    out.swap(queue_);
    return out;
  }

 private:
  status::StatusModel* model_;
  std::mutex mtx_;  // L6, leaf (except the legal L6 → L4 overflow alert)
  std::deque<core::EvictNotice> queue_;
};

// ------------------------------------------------------------- PerfTap ------
// M6a observe-only tap (modules/perf.md §5, decision #33): forwards every
// EvRequestDone to the PerfModel as a raw sample; all other events pass
// through unexamined. Mounted on the Pipeline's event fan-out alongside the
// StatusModel. Nothing routes on this data yet (M6c+).
class PerfTap final : public status::StatusSink {
 public:
  PerfTap(perf::PerfModel& model, status::StatusSink* alerts)
      : model_(&model), alerts_(alerts) {}

  void emit(const status::StatusEvent& ev) override {
    // M7.1 audit forwarding (decision #40): the tap that already samples
    // completions also sees the decision records — the fleet tuning ledger
    // accumulates from the SAME events the operator's JSONL carries, not
    // from a second channel that could disagree with the log.
    if (const auto* s = std::get_if<status::EvRequestStart>(&ev)) {
      // A priced KEEP is excluded here on purpose: this ledger answers what the
      // tuner DECIDED and where it disagreed with the naive baselines, and a
      // keep decided nothing (no runner-up, no baselines). The durable record
      // is the JSONL stream, which carries keeps; /stats keeps counting choices
      // so `placements`, `disagreement` and `quote` mean what they said before
      // keeps were priced (§5.3 pinned fields).
      if (!s->tune_via.empty() && !s->tune_keep) {
        perf::PerfModel::TunePlacement p;
        p.backend = s->backend;
        p.via = s->tune_via;
        p.div_hint = s->tune_div_hint;
        p.div_rr = s->tune_div_rr;
        p.price = s->tune_price;
        p.alt_hint = s->tune_alt_hint;
        p.alt_rr = s->tune_alt_rr;
        model_->note_tune_placement(s->session, p, util::now());
      }
    } else if (std::holds_alternative<status::EvTuneMigrate>(ev)) {
      model_->note_tune_migrated();
    }
    const auto* d = std::get_if<status::EvRequestDone>(&ev);
    if (d == nullptr) return;
    perf::Sample s;
    s.ttft_ms = static_cast<double>(d->ttft.count());
    s.tps = d->tps;
    s.tokens = static_cast<int64_t>(d->tokens);
    s.prompt_n = d->prompt_n;
    s.prompt_ms = d->prompt_ms;
    s.cache_n = d->cache_n;
    s.k_admit = d->k_admit;
    s.k_end = d->k_end;
    model_->ingest(d->backend, s, util::now());
    // The quote closes where the tokens are known (M7.1, decision #40).
    model_->note_tune_done_quote(d->session, d->backend, d->tokens);
    if (alerts_ == nullptr) return;
    // Drift alert (M6c, perf.md §3): EDGE-triggered, debounced per backend —
    // one Warn on the rising edge, one INFO line on recovery, nothing while
    // the state holds. The model only reports; the tap owns alert state.
    const bool suspect = model_->drift_suspect(d->backend);
    bool rising = false, falling = false;
    {
      std::lock_guard<std::mutex> g(mtx_);
      // Only SUSPECT names enter the set — inserting clean ones would shadow
      // the next rising edge. erase-count decides the recovery edge.
      if (suspect) rising = suspect_.insert(d->backend).second;
      else falling = suspect_.erase(d->backend) > 0;
    }
    if (rising)
      alerts_->emit(status::EvAlert{
          "perf_drift_suspect", util::LogLevel::Warn,
          d->backend + ": measured performance diverged > 2x from the "
                        "established estimate (see /stats perf)"});
    else if (falling)
      alerts_->emit(status::EvAlert{"perf_drift_suspect", util::LogLevel::Info,
                                    d->backend + ": measurements re-established"});
  }

 private:
  perf::PerfModel* model_;
  status::StatusSink* alerts_;  // usually the StatusModel; null = no alerts
  std::mutex mtx_;              // the tap runs on every worker thread
  std::set<std::string> suspect_;
};

// Bridges perf::PerfModel to the dependency-free core speed source (M6c):
// the k=1 hot decode-tps estimate, hot-gated exactly as tps_at dictates.
class PerfSpeedSource final : public core::MeasuredSpeedSource {
 public:
  explicit PerfSpeedSource(const perf::PerfModel& m) : m_(&m) {}
  bool measured_tps(std::string_view name, double& out) const override {
    return m_->tps_at(std::string(name), 1, out);  // speed tier = k=1 bin
  }

 private:
  const perf::PerfModel* m_;
};

// Bridges perf::PerfModel to the load tier's placement oracle (M6d): the
// three hot-gated reads, forwarded verbatim — the policy owns every fallback
// (llmp-spec §7.1 load tier).
class PerfPlacementOracle final : public core::PlacementOracle {
 public:
  explicit PerfPlacementOracle(const perf::PerfModel& m) : m_(&m) {}
  bool tps_at(std::string_view name, int k, double& out) const override {
    return m_->tps_at(std::string(name), k, out);
  }
  bool prefill_tps(std::string_view name, double& out) const override {
    return m_->prefill_tps(std::string(name), out);
  }
  bool gen_tokens(double& out) const override { return m_->gen_tokens(out); }
  // #41 (decision #41, workplan-41 §4.3): forward the fitted prefill FLOOR —
  // this one line is where the estimator's intercept reaches the score's
  // t_pre. No conversion: perf answers seconds on a trustworthy fit (its gate
  // is separate from, and harder than, prefill_tps's) and false everywhere it
  // denies — below the measured tier, unfitted, negative, or too thin. The
  // policy owns the fallback (0.0 ⇒ pre-#41 arithmetic), exactly as it owns
  // every other oracle fallback; the adapter adds no gate of its own.
  bool prefill_floor(std::string_view name, double& out_s) const override {
    return m_->prefill_floor(std::string(name), out_s);
  }
  // M7 (decision #39): the measured tier's posterior read. The clock read
  // lives HERE (app layer owns util::now(); core stays clock-free) — a fresh
  // read at query time is exactly what the age projection wants.
  bool rate_estimate(std::string_view name, int k,
                     core::RateEst& out) const override {
    double tps = 0.0, sigma = 0.0;
    if (!m_->measured_rate(std::string(name), k, util::now(), tps, sigma))
      return false;
    out.tps = tps;
    out.sigma_log = sigma;
    return true;
  }

 private:
  const perf::PerfModel* m_;
};

// ------------------------------------------------------------- StateStore ----
// M6b persistence (self-tuning.md §6, llmp-spec §5.6): ALL file I/O is
// app-owned; PerfModel stays pure. The file is PerfModel::snapshot_json's
// backends section wrapped in {ver, saved_ts} — never contains prompt
// content (privacy invariant extends to disk). Atomic write: tmp + rename;
// write failure = EvAlert + continue (never fatal). Load happens once at
// startup (single-threaded): missing/corrupt/unknown-version ⇒ cold start +
// one INFO. Identity rule (decision #30): backend keyed by NAME; a URL
// change discards that backend's stats (box may have been swapped). Ages in
// the file are relative to save time (steady clock cannot cross restarts),
// so the elapsed wall-clock gap is added to every entry's age_s before
// handing the document to PerfModel::load_json, which owns the discount and
// --stat-ttl semantics.
// M6f (decision #38): with --persist-bindings the SAME atomic doc also
// carries a root-level additive `bindings` array — session, backend NAME,
// full/chain checkpoint hashes (hex, mirrors digest.cpp's local doctrine),
// age_s. NO prompt content — hashes only, privacy invariant intact. Reload
// synthesizes a PromptDigest{full, chain} and rides the normal index() path
// (canonical is never consulted there — verified in affinity.cpp); entries
// older than --session-ttl (save age + restart gap) drop at load, the rest
// get a fresh last_seen (documented restart grace). No URL cross-check here
// (plan §7): stale KV is HARMLESS — a stale binding mis-routes at most one
// request, which re-binds. Flag off ⇒ the array is neither written nor read.
class StateStore {
 public:
  StateStore(std::string path, const util::Options& opts, perf::PerfModel& perf,
             status::StatusModel& model, core::AffinityIndex* affinity)
      : path_(std::move(path)),
        opts_(&opts),
        perf_(&perf),
        model_(&model),
        affinity_(affinity) {}

  void load() {
    std::ifstream in(path_, std::ios::binary);
    if (!in.good()) {  // absent = normal first run with the flag enabled
      util::log(util::LogLevel::Info, kModule,
                "state: no readable file at " + path_ + " (cold start)");
      return;
    }
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    const auto parsed = json::parse(text);
    auto* v = std::get_if<json::Value>(&parsed);
    if (v == nullptr || !v->is_object() || v->at("ver").as_int(0) != 1 ||
        !v->at("backends").is_object()) {
      util::log(util::LogLevel::Info, kModule,
                "state: unreadable or unsupported version in " + path_ +
                    " (cold start)");
      return;
    }
    double elapsed = 0.0;  // wall gap since save (age rebasing, see above)
    const double saved = v->at("saved_ts").as_double(-1.0);
    if (saved >= 0.0) {
      elapsed = static_cast<double>(wall_epoch()) - saved;
      if (elapsed < 0.0) elapsed = 0.0;  // clock moved back: trust the file
    }
    json::Value seed = json::Value::object();
    seed["backends"] = json::Value::object();
    // Global gen_tokens EWMA (M6d): age-rebase like the entries, then
    // load_json owns the discount. Absent in pre-M6d files — tolerated.
    if (v->at("gen_tokens").is_object()) {
      json::Value gv = v->at("gen_tokens");
      if (gv.at("age_s").is_number())
        gv["age_s"] = json::Value(gv.at("age_s").as_double(0.0) + elapsed);
      seed["gen_tokens"] = std::move(gv);
    }
    size_t kept = 0, dropped = 0;
    for (const auto& [name, b] : v->at("backends").items()) {
      const util::BackendOpt* cfg = nullptr;
      for (const auto& bo : opts_->backends)
        if (bo.name == name) cfg = &bo;
      if (cfg == nullptr || !b.is_object() || !b.at("age_s").is_number() ||
          b.at("url").as_string() != backend_url(*cfg)) {
        ++dropped;  // unknown name (gone) or URL swap ⇒ discard (§6)
        continue;
      }
      json::Value e = b;  // copy; age-rebase the copy only
      e["age_s"] = json::Value(b.at("age_s").as_double(0.0) + elapsed);
      seed["backends"][name] = std::move(e);
      ++kept;
    }
    const bool loaded = perf_->load_json(seed, util::now(), opts_->stat_ttl);
    util::log(util::LogLevel::Info, kModule,
              "state: loaded " + std::to_string(kept) + " backend(s), " +
                  std::to_string(dropped) + " discarded (" +
                  std::to_string(static_cast<long long>(elapsed)) +
                  " s old) → " + (loaded ? "seeded" : "cold start"));
    reload_bindings(*v, elapsed);
  }

  // Called by the ticker on --state-save-interval and once by main AFTER all
  // joins (final state). Never concurrent with itself; safe anytime.
  void save() {
    if (path_.empty()) return;
    json::Value snap = perf_->snapshot_json(util::now());
    json::Value& be = snap["backends"];
    for (const auto& bo : opts_->backends)  // identity stamps for load-time
      if (be.has(bo.name)) be[bo.name]["url"] = json::Value(backend_url(bo));
    json::Value root = json::Value::object();
    root["ver"] = json::Value(static_cast<int64_t>(1));
    root["saved_ts"] = json::Value(static_cast<double>(wall_epoch()));
    root["backends"] = std::move(be);
    if (snap.has("gen_tokens"))  // global EWMA (M6d) rides alongside backends
      root["gen_tokens"] = snap["gen_tokens"];
    if (affinity_ != nullptr) root["bindings"] = save_bindings();

    const std::string tmp = path_ + ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out.good()) { write_failed("open " + tmp); return; }
    out << json::dump(root) << '\n';
    out.flush();
    if (!out.good()) {
      out.close();
      ::remove(tmp.c_str());
      write_failed("write " + tmp);
      return;
    }
    out.close();
    if (::rename(tmp.c_str(), path_.c_str()) != 0) {
      ::remove(tmp.c_str());
      write_failed("rename to " + path_);
      return;
    }
  }

 private:
  // ---- M6f bindings (decision #38): hash-only rows, same doc, ver stays 1.
  // Hex = a||b, 16 nibbles each — mirrors digest.cpp's local-hex doctrine
  // (util stays kitchen-sink-free, no shared helper demanded).
  static std::string hash_hex(const util::Hash2& h) {
    char buf[33];
    std::snprintf(buf, sizeof buf, "%016llx%016llx",
                  static_cast<unsigned long long>(h.a),
                  static_cast<unsigned long long>(h.b));
    return std::string(buf, 32);
  }
  static bool hash_unhex(std::string_view s, util::Hash2& out) {
    if (s.size() != 32) return false;
    uint64_t v[2] = {0, 0};
    for (size_t i = 0; i < 32; ++i) {
      const char c = s[i];
      const int n = (c >= '0' && c <= '9')   ? c - '0'
                    : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                    : (c >= 'A' && c <= 'F') ? c - 'A' + 10
                                             : -1;
      if (n < 0) return false;
      v[i / 16] = (v[i / 16] << 4) | static_cast<uint64_t>(n);
    }
    out = util::Hash2{v[0], v[1]};
    return true;
  }
  // BackendId is positional (main assigns i+1 in Options order — §1.2).
  const util::BackendOpt* backend_for_id(core::BackendId id) const {
    if (id == 0 || id > opts_->backends.size()) return nullptr;
    return &opts_->backends[static_cast<size_t>(id - 1)];
  }
  core::BackendId id_for_backend(std::string_view name) const {
    for (size_t i = 0; i < opts_->backends.size(); ++i)
      if (opts_->backends[i].name == name)
        return static_cast<core::BackendId>(i + 1);
    return 0;  // name gone from the config ⇒ entry is dropped (#34 doctrine)
  }
  // Frozen json API has no array-append (json.md §1) — established doctrine
  // (perf.cpp, status/view.cpp): compose via dump→concat→parse.
  static json::Value json_array(const std::vector<json::Value>& elems) {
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

  json::Value save_bindings() const {
    const util::TimePoint now = util::now();
    std::vector<json::Value> rows;
    affinity_->for_each([&](const core::Binding& b) {
      const util::BackendOpt* cfg = backend_for_id(b.backend);
      if (cfg == nullptr) return;  // unnameable id: cannot key the row by NAME
      json::Value e = json::Value::object();
      e["session"] = json::Value(b.session_id);
      e["backend"] = json::Value(cfg->name);
      e["full"] = json::Value(hash_hex(b.digest_full));
      std::vector<json::Value> chain;
      chain.reserve(b.chain.size());
      for (const auto& h : b.chain) chain.push_back(json::Value(hash_hex(h)));
      e["chain"] = json_array(chain);  // ≤ 64 by the #28 cost cap — no clamp
      e["age_s"] = json::Value(
          static_cast<double>(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  now - b.last_seen)
                  .count()) /
          1000.0);
      rows.push_back(std::move(e));
    });
    return json_array(rows);
  }

  // Rides the NORMAL index() path: it consults ONLY full + chain (verified
  // in affinity.cpp), so a synthesized digest is a faithful reload — and
  // EvSessionBound("load") records make the restoration visible. Survivors
  // restart their last_seen at boot (documented grace, decision #38); the
  // age filter matches the sweep boundary (>= ttl ⇒ the sweep would have
  // taken it — the disk copy is simply already expired).
  void reload_bindings(const json::Value& root, double elapsed) {
    if (affinity_ == nullptr) return;  // flag off ⇒ the array is ignored
    const json::Value& arr = root.at("bindings");
    if (!arr.is_array()) return;       // written by a flagless or old binary
    const double ttl_s =
        static_cast<double>(opts_->session_ttl.count()) / 1000.0;  // ms unit
    size_t ok = 0, dropped = 0;
    for (const auto& e : arr.elems()) {
      util::Hash2 full{};
      std::vector<util::Hash2> chain;
      // Chain cap: our writer emits ≤ 64 (#28 cost cap); 4096 is 64× headroom
      // for a future cap raise. A bigger array means a tampered/corrupt file —
      // drop the row, never copy megabytes into checkpoints_ (1:1 map fan-out).
      constexpr size_t kMaxChain = 4096;
      bool good = e.is_object() && !e.at("session").as_string().empty() &&
                  id_for_backend(e.at("backend").as_string()) != 0 &&
                  hash_unhex(e.at("full").as_string(), full) &&
                  e.at("chain").elems().size() <= kMaxChain;
      if (good) {
        for (const auto& c : e.at("chain").elems()) {
          util::Hash2 h{};
          if (!hash_unhex(c.as_string(), h)) {
            good = false;
            break;
          }
          chain.push_back(h);
        }
        if (chain.empty()) good = false;  // resolve needs ≥ 1 checkpoint
      }
      if (good && ttl_s > 0.0 &&
          e.at("age_s").as_double(0.0) + elapsed >= ttl_s)
        good = false;  // expired across the restart gap
      if (!good) {
        ++dropped;
        continue;
      }
      core::PromptDigest d;  // canonical NEVER consulted by index()
      d.full = full;
      d.chain = std::move(chain);
      affinity_->index(e.at("session").as_string(), d,
                       id_for_backend(e.at("backend").as_string()),
                       util::now());
      ++ok;
    }
    util::log(util::LogLevel::Info, kModule,
              "state: bindings restored " + std::to_string(ok) + ", dropped " +
                  std::to_string(dropped));
  }

  static int64_t wall_epoch() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
  }
  static std::string backend_url(const util::BackendOpt& b) {
    return "http://" + b.host + ":" + std::to_string(b.port);
  }
  void write_failed(const std::string& what) {
    // Alert + continue (§6): persistence loss degrades observability, never
    // serving. Code is additive to the shared EvAlert enum (llmp-spec §5.4).
    util::log(util::LogLevel::Error, kModule, "state: write failed: " + what);
    model_->emit(status::EvAlert{
        "state_write_failed", util::LogLevel::Error, "state file write failed: " + what});
  }

  std::string path_;
  const util::Options* opts_;
  perf::PerfModel* perf_;
  status::StatusModel* model_;
  core::AffinityIndex* affinity_;  // nullptr = --persist-bindings off (M6f)
};

// ------------------------------------------------------- Shutdown view ------
// The §1.6 retirement log line: emitted on the view thread (T5) during the
// render pass that observes stop_requested — immediately before T5 joins, so
// the console records its own retirement.
class ShutdownNoticeView : public status::View {
 public:
  void render(util::TimePoint, status::StatusModel&) override {
    if (!logged_ && util::stop_requested().load(std::memory_order_relaxed)) {
      logged_ = true;
      util::log(util::LogLevel::Info, kModule,
                "Shutdown: all workers joined; status views retiring");
    }
  }

 private:
  bool logged_ = false;
};

// ------------------------------------------------------------- fd budget ----
// llmp-spec §8: need = max_clients + Σ(slots+2) + 32; query RLIMIT_NOFILE,
// attempt to raise the soft limit to hard; if still short, shrink the
// effective --max-clients (WARN). The effective value lands in the banner.
struct FdBudget {
  uint64_t need = 0;
  uint64_t limit = 0;        // effective soft limit after the raise attempt
  int effective_max_clients = 0;
  bool raised = false;
  bool shrunk = false;
};

FdBudget setup_fd_budget(util::Options& opts) {
  FdBudget fd;
  uint64_t reserve = 32;  // §8 fixed headroom
  for (const auto& b : opts.backends)
    reserve += static_cast<uint64_t>(b.slots) + 2ULL;  // one Client pool each
  fd.need = reserve + static_cast<uint64_t>(opts.max_clients);

  struct rlimit lim {};
  if (::getrlimit(RLIMIT_NOFILE, &lim) != 0) {
    fd.limit = 0;  // unknown: report 0, keep the configured max_clients
    fd.effective_max_clients = opts.max_clients;
    return fd;
  }
  if (lim.rlim_cur < lim.rlim_max) {
    struct rlimit want = lim;
    want.rlim_cur = lim.rlim_max;
    if (::setrlimit(RLIMIT_NOFILE, &want) == 0) fd.raised = true;
  }
  if (::getrlimit(RLIMIT_NOFILE, &lim) != 0) fd.raised = false;
  fd.limit = lim.rlim_cur == RLIM_INFINITY ? ~uint64_t{0} : lim.rlim_cur;

  if (lim.rlim_cur != RLIM_INFINITY &&
      fd.need > static_cast<uint64_t>(lim.rlim_cur)) {
    const long long room =
        static_cast<long long>(lim.rlim_cur) - static_cast<long long>(reserve);
    const int shrunk = room < 1 ? 1 : static_cast<int>(room);
    util::log(util::LogLevel::Warn, kModule,
              "fd limit " + std::to_string(lim.rlim_cur) +
                  " is below the need (" + std::to_string(fd.need) +
                  "); reducing max-clients from " +
                  std::to_string(opts.max_clients) + " to " +
                  std::to_string(shrunk));
    opts.max_clients = shrunk;
    fd.effective_max_clients = shrunk;
    fd.shrunk = true;
  } else {
    fd.effective_max_clients = opts.max_clients;
  }
  return fd;
}

// ----------------------------------------------------------------- banner ---
// §1.5 — the operator's ground truth, all at Info through util::log (stderr,
// or --log-file). The "listening on <host>:<port>" line carries the EFFECTIVE
// bound port (bind-0 discovery for tests, like mockllama's stdout handshake).
void print_banner(const util::Options& opts, uint16_t bound_port,
                  const FdBudget& fd) {
  util::log(util::LogLevel::Info, kModule,
            std::string("llmp ") + llmp::version() + " (" + llmp::build_type() +
                ", " + llmp::compiler() + ")");
  util::log(util::LogLevel::Info, kModule,
            "listening on " + opts.listen_host + ":" + std::to_string(bound_port));
  for (const auto& b : opts.backends) {
    std::string line = "backend " + b.name + " url=http://" + b.host + ":" +
                       std::to_string(b.port) + " slots=" + std::to_string(b.slots) +
                       " speed=" + std::to_string(b.speed);
    if (!b.model.empty()) line += " model=" + b.model;
    util::log(util::LogLevel::Info, kModule, line);
  }
  const char* bfp = opts.bound_full_policy == util::BoundFullPolicy::Wait
                        ? "wait"
                        : (opts.bound_full_policy == util::BoundFullPolicy::Spill
                               ? "spill"
                               : "reject");
  util::log(util::LogLevel::Info, kModule,
            std::string("policy: queue-timeout=") + dur_str(opts.queue_timeout) +
                " bound-full=" + bfp + " cache-reserve=" + dur_str(opts.cache_reserve) +
                " session-ttl=" + dur_str(opts.session_ttl) +
                " max-bindings=" + std::to_string(opts.max_bindings) +
                " warm-penalty=" +
                (opts.warm_penalty_enabled ? std::to_string(opts.warm_penalty)
                                           : std::string("off")) +
                " retries=" + std::to_string(opts.retries));
  util::log(util::LogLevel::Info, kModule,
            "health: interval=" + dur_str(opts.health_interval) +
                " offline-probe-interval=" + dur_str(opts.offline_probe_interval) +
                " probe-timeout=" + dur_str(opts.probe_timeout) +
                " tick=" + dur_str(opts.tick_interval) +
                " idle-conn-reap=" + dur_str(opts.idle_conn_reap) +
                " erase-on-evict=" + (opts.erase_on_evict ? "on" : "off"));
  util::log(util::LogLevel::Info, kModule,
            "status: interval=" + dur_str(opts.status_interval) +
                " request-log=" + (opts.request_log ? "on" : "off") +
                " backend-header=" + (opts.send_backend_header ? "on" : "off") +
                " jsonl=" + (opts.log_json ? "on" : "off"));
  util::log(util::LogLevel::Info, kModule,
            "fds: need=" + std::to_string(fd.need) +
                " limit=" +
                (fd.limit == ~uint64_t{0} ? std::string("unlimited")
                                          : std::to_string(fd.limit)) +
                (fd.raised ? " (raised to hard)" : std::string()) +
                " max-clients=" + std::to_string(fd.effective_max_clients) +
                (fd.shrunk ? " (shrunk to fit)" : std::string()));
}

// ------------------------------------------------------------ ticker wake ----
// Sleeps `ms`, returning false if the stop flag / wake pipe fired first
// (llmp-spec §4.4: pipe + bounded slices, never a blind long sleep).
bool ticker_sleep(int ms) {
  const int wfd = util::wakeup_fd();
  if (wfd < 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    return !util::stop_requested().load(std::memory_order_relaxed);
  }
  pollfd p{wfd, POLLIN, 0};
  const int r = ::poll(&p, 1, ms);
  if (r > 0) {  // drain the self-pipe so a later wait actually blocks
    char sink[64];
    while (::read(wfd, sink, sizeof sink) > 0) {
    }
  }
  return !util::stop_requested().load(std::memory_order_relaxed);
}

}  // namespace

int main(int argc, char** argv) {
  // ---- §1.1 CLI → Options → validate (exit 2 on usage/config error) ----
  const util::ParseResult parsed = util::parse_args(argc, argv);
  if (const auto* code = std::get_if<int>(&parsed.value))
    return *code;  // --help / --version already printed to stdout (exit 0)
  if (const auto* err = std::get_if<std::string>(&parsed.value)) {
    std::fprintf(stderr, "llmp: %s\n", err->c_str());
    return 2;
  }
  util::Options opts = std::get<util::Options>(parsed.value);
  if (const std::string verr = util::validate(opts); !verr.empty()) {
    std::fprintf(stderr, "llmp: config error: %s\n", verr.c_str());
    return 2;
  }

  util::log_init(opts.log_level, opts.log_file, opts.log_json);
  util::install_signal_handlers();

  // ---- v0.3 dashboard read credential ----
  // Minted only when there IS a secret to keep out of a browser: with no API
  // key configured the read lane is open anyway (`curl :8108/stats` has been
  // unauthenticated since v0.1), and printing a secret nobody needs is its own
  // exposure. --ui-token / $LLMP_UI_TOKEN wins; validate() bounded the length
  // and argparse bounded the charset to what survives a <meta> and a Bearer
  // header untouched.
  if (opts.ui && opts.ui_token.empty() && !opts.api_keys.empty())
    opts.ui_token = util::random_hex(16);
  if (!opts.ui_token.empty()) {
    // Once, at Info, because it is the only place the minted value exists and
    // the operator needs it to reach /stats from anything but the page.
    util::log(util::LogLevel::Info, kModule,
              "dashboard token (read-only: /stats, /stats/stream) " + opts.ui_token);
  }

  // ---- §8 fd budget: raise RLIMIT_NOFILE, shrink --max-clients if short ----
  const FdBudget fd = setup_fd_budget(opts);

  // ---- §1.2 component assembly ----
  status::StatusModel model;
  EvictQueue evicts(model);

  core::BackendRegistry registry(opts);
  core::AffinityIndex affinity(
      core::AffinityIndex::Config{opts.session_ttl, opts.max_bindings}, &model,
      [&evicts](core::EvictNotice n) { evicts.push(std::move(n)); });  // C10
  // M6 perf stack (self-tuning.md §5, decision #35) — constructed HERE (not
  // at the Pipeline wiring below) because TunedPolicy needs it. At
  // --tune=off the tier is unwired: no tap, no /stats section, no placement
  // input — byte-identical v0.1.1. The speed tier reads it through the
  // dependency-free core interface; the adapter below is the only bridge.
  perf::PerfModel::Config pcfg;
  pcfg.half_life_s = static_cast<double>(opts.tune_half_life.count()) / 1000.0;
  pcfg.min_samples = opts.tune_min_samples;
  // M7: the measured submodel exists at exactly one tier (§7.1, decision #39)
  // — below it the model fuses no posteriors and its snapshots never grow
  // the `measured` key, which is how the lower tiers stay byte-frozen.
  pcfg.measured = opts.tune == util::TuneLevel::Measured;
  perf::PerfModel perf_model{pcfg};
  const bool tuned = opts.tune != util::TuneLevel::Off;
  // Drift alerts only when the tap runs at all (observe + speed tiers).
  PerfTap perf_tap{perf_model,
                   tuned ? static_cast<status::StatusSink*>(&model) : nullptr};

  PerfSpeedSource speed_src{perf_model};
  PerfPlacementOracle placement_src{perf_model};

  core::StaticWeightPolicy static_policy(affinity, opts);
  core::TunedPolicy tuned_policy(affinity, opts,
                                 opts.tune == util::TuneLevel::Speed
                                     ? &speed_src
                                     : nullptr);
  core::LoadPolicy load_policy(affinity, opts,
                               opts.tune == util::TuneLevel::Load
                                   ? &placement_src
                                   : nullptr);
  core::CachePolicy cache_policy(affinity, opts,
                                 opts.tune == util::TuneLevel::Cache
                                     ? &placement_src
                                     : nullptr);
  // measured tier (§7.1, decision #39): cache scoring on the same oracle,
  // plus the posterior-fed cold bins and the migration veto. The veto is
  // OFF at margin ≤ 1.0 — the seam gate in Router and this config agree by
  // reading the same option.
  core::MeasuredPolicy measured_policy(
      affinity, opts, &placement_src,
      core::MigrationConfig{opts.migrate_margin, opts.migrate_dwell,
                            opts.migrate_cooldown});
  core::SelectionPolicy& policy =
      opts.tune == util::TuneLevel::Speed
          ? static_cast<core::SelectionPolicy&>(tuned_policy)
      : opts.tune == util::TuneLevel::Load
          ? static_cast<core::SelectionPolicy&>(load_policy)
      : opts.tune == util::TuneLevel::Cache
          ? static_cast<core::SelectionPolicy&>(cache_policy)
      : opts.tune == util::TuneLevel::Measured
          ? static_cast<core::SelectionPolicy&>(measured_policy)
          : static_cast<core::SelectionPolicy&>(static_policy);
  // Router-emitted facts reach the audit tap too (M7.1, decision #40): the
  // migration seam fires HERE, not in the pipeline, and the fleet ledger
  // must count exactly what the stream carries — ONE fan-out, not a second
  // channel that could disagree with the log. Below the tuned tier the tap
  // is unwired and the router keeps the bare model (v0.1.1's path).
  status::FanoutSink router_sinks(
      tuned ? std::vector<status::StatusSink*>{&model, &perf_tap}
            : std::vector<status::StatusSink*>{&model});
  core::Router router(registry, affinity, policy, opts,
                      tuned ? static_cast<status::StatusSink*>(&router_sinks)
                            : static_cast<status::StatusSink*>(&model),
                      nullptr);

  // M7 startup wiring of the operator's facts (§7.1): the speed= hint IS the
  // level prior in tok/s at this tier (static tier reads it as a relative
  // weight — same flag, per-tier semantics, documented in §9 help), slots=
  // is the curve knot, class= pools shape and level. The ticker adds /props
  // fingerprint classes for the UNtagged backends, so the explicit set is
  // remembered here — an explicit class= is never overwritten by a
  // fingerprint.
  std::set<std::string> explicit_class;
  if (opts.tune == util::TuneLevel::Measured) {
    for (const auto& b : opts.backends) {
      perf_model.set_measured_hint(b.name, b.speed, b.pool_class, b.slots);
      if (!b.pool_class.empty()) explicit_class.insert(b.name);
    }
  }

  // The server is built below the gauge pull that reports its connection count,
  // so the pull reaches it through this pointer instead of a reference. Atomic
  // because the health poller may read it while main() is still constructing:
  // null simply means "nothing is listening yet", which is the true answer.
  std::atomic<const http::Server*> server_gauge{nullptr};

  // C18 gauges — pulled BEFORE L4 (StatusModel enforces the unlocked window):
  // Server::active_conns (L1), Router::snapshot + queued_oldest_age (L3),
  // AffinityIndex::size, Adapter erase counters. The pull supplies the
  // backend rows; the event mirror merges health on top (status.md §4).
  std::map<std::string, llamacpp::Adapter*> adapters_by_name;  // wired below
  // The KV panel's cache (v0.3, --ui-slots). Declared here because the gauge
  // pull below is its reader; the health-poller thread is its only writer and
  // set_slots_cache() hands it out where the poller is built.
  llamacpp::SlotsCache slots_cache;
  // The backend identity cache (v0.4, /props). Same reader/writer split as the
  // KV cache — gauge pull reads, poller thread writes — but unconditional: one
  // static fetch per backend per healthy epoch is cheap enough that no flag is
  // needed, and the answer belongs in /stats for the operator who runs llmp
  // without a page and curls it.
  llamacpp::PropsCache props_cache;
  // The backend scoreboard cache (v0.4, --ui-backend-metrics DEFAULT OFF).
  // Wired unconditionally like the KV cache — the POLLER gates on the flag;
  // the gauge pull below does too, because with the flag off the honest
  // render is the "off" default and not a cache lookup.
  llamacpp::MetricsCache metrics_cache;
  model.set_pull_gauges([&router, &affinity, &adapters_by_name, &server_gauge,
                         &slots_cache, &props_cache, &metrics_cache, &opts](
                            status::StatusModel::Snapshot& s) {
    const util::TimePoint now = util::now();
    for (const auto& b : router.snapshot(now)) {
      status::StatusModel::BackendSnap* row = nullptr;
      for (auto& e : s.backends)
        if (e.name == b.cfg.name) row = &e;
      if (!row) {
        s.backends.emplace_back();
        row = &s.backends.back();
        row->name = b.cfg.name;
      }
      row->url = "http://" + b.cfg.host + ":" + std::to_string(b.cfg.port);
      row->slots = b.cfg.slots;
      row->active = b.active;
      row->queued = b.queued;
      row->warm_holder = b.warm_holder;
      row->last_error = b.last_error;
      row->last_down_since = b.down_since;
      row->oldest_lease_age_s = b.oldest_lease_age_s;
      if (auto it = adapters_by_name.find(b.cfg.name);
          it != adapters_by_name.end()) {
        row->erase_count = it->second->erase_count();
        // M7 probe ledger (§5.3 `probing`): pulled in the same breath as
        // erase_count — relaxed atomic loads, leaf, never waiting on I/O.
        row->probing_requests = it->second->probe_requests();
        row->probing_ok = it->second->probe_ok();
        row->probing_tokens = it->second->probe_tokens();
      }
    }
    // §5.3 KV slot detail (v0.3), for EVERY row the snapshot will carry. Only
    // when polling is on: with --no-ui-slots each row keeps its "off" default,
    // which is the honest answer and costs no lookup. The cache is a leaf mutex
    // held only long enough to copy, so this stays inside the C18 contract —
    // a wedged backend can make the panel stale, never make a reader wait.
    if (opts.ui_slots) {
      for (auto& row : s.backends) {
        const llamacpp::SlotsCache::Entry e = slots_cache.get(row.name);
        row.slots_state = status_slots_state(e.state);
        row.slots_note = e.note;
        // Dated only when a read actually produced rows or carried them: the
        // age of a 501 or of "no poll yet" would read like a usable panel that
        // has simply gone quiet.
        const bool datable =
            e.at != util::TimePoint{} &&
            (e.state == llamacpp::SlotsCache::State::Ok ||
             e.state == llamacpp::SlotsCache::State::Unavailable);
        row.slots_age_s =
            datable ? std::chrono::duration<double>(now - e.at).count() : -1.0;
        for (const llamacpp::SlotsCache::Slot& sl : e.rows) {
          row.slots_detail.push_back(status::StatusModel::SlotSnap{
              sl.id, sl.state, sl.n_ctx, sl.n_prompt, sl.n_cache, sl.n_predict,
              sl.cache_prompt, sl.prefill_only});
        }
      }
    }
    // §5.3 backend identity (v0.4) for EVERY row, filled from the cache the
    // poller writes once per healthy epoch. Unconditional (no flag gates it):
    // the leaf mutex is held only for the copy, so this costs two map lookups
    // per row per pull and never waits on I/O. The age gets dated under the
    // same rule as the KV rows: only a read that produced (or carried) facts
    // has an age worth printing — the date of a 404 would read like a panel
    // that has gone quiet.
    for (auto& row : s.backends) {
      const llamacpp::PropsCache::Entry p = props_cache.get(row.name);
      row.props_state = status_props_state(p.state);
      row.props_note = p.note;
      const bool datable =
          p.at != util::TimePoint{} &&
          (p.state == llamacpp::PropsCache::State::Ok ||
           p.state == llamacpp::PropsCache::State::Unavailable);
      row.props_age_s =
          datable ? std::chrono::duration<double>(now - p.at).count() : -1.0;
      row.props.build_info = p.props.build_info;
      row.props.model_alias = p.props.model_alias;
      row.props.total_slots = p.props.total_slots;
      row.props.n_ctx = p.props.n_ctx;
      row.props.vision = p.props.vision;
      row.props.sleeping = p.props.sleeping;
    }
    // §5.3 backend scoreboard (v0.4) — flag-gated, like the KV rows: with
    // --no-ui-backend-metrics (the default) every row keeps its honest
    // "off"/-1 defaults and no cache is consulted. With the flag on, the
    // same leaf-mutex copy-out as props: two map lookups per row per pull,
    // never waiting on I/O.
    if (opts.ui_backend_metrics) {
      for (auto& row : s.backends) {
        const llamacpp::MetricsCache::Entry e = metrics_cache.get(row.name);
        row.metrics_state = status_metrics_state(e.state);
        row.metrics_note = e.note;
        // Dated only for reads that produced or carried facts: the age of a
        // 404 or of "no poll yet" would read like a live panel gone quiet.
        const bool datable =
            e.at != util::TimePoint{} &&
            (e.state == llamacpp::MetricsCache::State::Ok ||
             e.state == llamacpp::MetricsCache::State::Unavailable);
        row.metrics_age_s =
            datable ? std::chrono::duration<double>(now - e.at).count() : -1.0;
        row.metrics.live_state = e.metrics.live_state;
        row.metrics.live_queued = e.metrics.live_queued;
        row.metrics.live_running = e.metrics.live_running;
        row.metrics.live_waiting = e.metrics.live_waiting;
        row.metrics.live_admitting = e.metrics.live_admitting;
        row.metrics.live_outside_slots = e.metrics.live_outside_slots;
        row.metrics.live_tok_s = e.metrics.live_tok_s;
        row.metrics.requests = e.metrics.requests;
        row.metrics.prompt_tokens = e.metrics.prompt_tokens;
        row.metrics.reused = e.metrics.reused;
        row.metrics.output_tokens = e.metrics.output_tokens;
        row.metrics.prompt_ms = e.metrics.prompt_ms;
        row.metrics.decode_ms = e.metrics.decode_ms;
        row.metrics.conv_requests_reused = e.metrics.conv_requests_reused;
        row.metrics.conv_reused_tokens = e.metrics.conv_reused_tokens;
        row.metrics.conv_parks = e.metrics.conv_parks;
        row.metrics.conv_restores = e.metrics.conv_restores;
        row.metrics.conv_evictions = e.metrics.conv_evictions;
        row.metrics.conv_bytes = e.metrics.conv_bytes;
        row.metrics.conv_budget_mib = e.metrics.conv_budget_mib;
      }
    }
    s.queue_depth = router.queued_total();
    s.bindings_total = static_cast<int>(affinity.size());
    // §5.3 "clients_active": connections OPEN TO llmp (one per client, kept
    // alive across requests), which is what "how many callers are on me right
    // now" means and what --max-clients caps. Connections to the BACKENDS are
    // not counted here — they are exactly the in-flight slots, already reported
    // per backend. L1 is a leaf, and this is read outside L4 as required.
    if (const auto* srv = server_gauge.load(std::memory_order_relaxed))
      s.clients_active = srv->active_conns();
    // §5.3: 0 when queue_depth == 0 — the Router gauge returns 0.0 with no
    // waiters at the source (NOTE(M5a): the former -1.0 sentinel + app clamp
    // is reconciled in router.cpp; the C18 pull is emitted verbatim).
    s.queued_oldest_age_s = router.queued_oldest_age(now);
  });

  // One Client (max_conns = slots + 2, §8) + one Adapter per backend, in
  // Options order — positional identity with BackendId i+1 (adapter.hpp
  // NOTE(M4)) — so adapters_by_name is only a gauge convenience.
  std::map<std::string, std::unique_ptr<http::Client>> clients;
  std::vector<std::unique_ptr<llamacpp::Adapter>> adapters;
  std::vector<llamacpp::Adapter*> adapter_ptrs;
  llamacpp::ModelRegistry models;
  core::BackendId bid = 0;
  for (const auto& b : opts.backends) {
    ++bid;
    http::Client::Config cc;
    cc.host = b.host;
    cc.port = b.port;
    cc.max_conns = static_cast<size_t>(b.slots) + 2;  // §8
    cc.connect_timeout = opts.connect_timeout;
    cc.nonstream_read_timeout = util::Duration{600000};  // §8: 600 s non-stream
    cc.probe_timeout = opts.probe_timeout;
    cc.idle_reap = opts.idle_conn_reap;
    auto client = std::make_unique<http::Client>(cc);
    http::Client* client_raw = client.get();
    clients[b.name] = std::move(client);
    auto adapter = std::make_unique<llamacpp::Adapter>(bid, *client_raw, &model,
                                                       opts.log_level);
    adapters_by_name[b.name] = adapter.get();
    adapter_ptrs.push_back(adapter.get());
    adapters.push_back(std::move(adapter));
  }

  llamacpp::HealthPoller poller(adapter_ptrs, router, models, opts);
  // The KV panel is polled, not derived (llmp-spec §5.3 slots_detail): the
  // poller is the only writer, the gauge pull above is the reader. Handed out
  // BEFORE the poller thread starts, so no tick can run without a place to put
  // what it reads.
  poller.set_slots_cache(&slots_cache);
  // Identity rides the same handout (v0.4): the poller is the only writer and
  // gets its place to put the answer before the poller thread starts.
  poller.set_props_cache(&props_cache);
  // The scoreboard cache too — the flag lives inside metrics_polling(), so
  // handing it out unconditionally costs a default build nothing.
  poller.set_metrics_cache(&metrics_cache);

  std::map<std::string, http::Client*> raw_clients;
  for (auto& [name, c] : clients) raw_clients[name] = c.get();
  // M6b persistence (self-tuning.md §6): opt-in; absent flag ⇒ zero file
  // I/O, and validate() guarantees a tier is active whenever a file is set
  // (decision #35). Load precedes serving so the first request already sees
  // seeded stats; saves run on the ticker and once after the shutdown joins.
  StateStore state(opts.state_file, opts, perf_model, model,
                   opts.persist_bindings ? &affinity : nullptr);  // M6f
  if (!opts.state_file.empty()) state.load();
  // M6c tier gate: at --tune=off the fan-out and the /stats "perf" section
  // are BOTH unwired (Deps null defaults ⇒ /stats byte-identical v0.1.1).
  proxy::Pipeline::Deps deps{router,       affinity,  registry, models,
                             model,        opts,      std::move(raw_clients),
                             util::stop_requested(),
                             tuned ? static_cast<status::StatusSink*>(&perf_tap)
                                   : nullptr,
                             tuned ? &perf_model : nullptr,
                             status::StatsMeta{}};
  const util::TimePoint ready_at = util::now();  // /stats meta.uptime_s base

  // ---- §1.4 http server: limits + handler ----
  http::Server server;
  server_gauge.store(&server, std::memory_order_relaxed);
  server.set_limits(32U << 10, opts.max_body_bytes, opts.max_clients,
                    opts.client_idle_timeout);
  std::string err;
  if (!server.listen(opts.listen_host, opts.listen_port, err)) {
    util::log(util::LogLevel::Error, kModule, "listen " + opts.listen_host +
                                                  ":" + std::to_string(opts.listen_port) +
                                                  " failed: " + err);
    return 3;
  }

  // ---- §1.5 banner (effective bound port — bind-0 discovery handshake) ----
  print_banner(opts, server.port(), fd);

  // The Pipeline is built AFTER the socket is bound, because the /stats
  // envelope carries the resolved bound address (--port 0 hands out an ephemeral
  // one) and a by-value meta filled here can never be observed half-written by a
  // handler: the accept loop has not started yet.
  deps.meta.version = llmp::version();
  deps.meta.build = llmp::build_type();
  deps.meta.listen = opts.listen_host + ":" + std::to_string(server.port());
  deps.meta.tune = util::to_string(opts.tune);
  deps.meta.started = ready_at;
  deps.meta.ui = opts.ui;
  deps.meta.ui_slots = opts.ui_slots;
  deps.meta.ui_interval_s = util::is_indefinite(opts.ui_interval)
                                ? -1.0
                                : static_cast<double>(opts.ui_interval.count()) / 1000.0;
  // The KV cadence beside the tick cadence (both are operator-set): the page
  // needs it to say whether "read 9s ago" is normal or a stalled poller.
  // validate() already bounds both to a finite > 0, so no inf clamp is needed.
  deps.meta.ui_slots_interval_s =
      util::is_indefinite(opts.ui_slots_interval)
          ? 0.0
          : static_cast<double>(opts.ui_slots_interval.count()) / 1000.0;
  // The /metrics tier (v0.4): meta carries the flag so the page can say the
  // scoreboard line was never asked for, and the cadence so a stale
  // scoreboard is measured against its own interval, not a guess.
  deps.meta.ui_backend_metrics = opts.ui_backend_metrics;
  deps.meta.ui_backend_metrics_interval_s =
      util::is_indefinite(opts.ui_backend_metrics_interval)
          ? 0.0
          : static_cast<double>(opts.ui_backend_metrics_interval.count()) / 1000.0;
  proxy::Pipeline pipeline(std::move(deps));

  // ---- §1.3 threads: ticker (T3), health poller (T4), views (T5) ----
  const int tick_ms =
      opts.tick_interval.count() > 0 && !util::is_indefinite(opts.tick_interval)
          ? static_cast<int>(
                opts.tick_interval.count() < 100 ? opts.tick_interval.count() : 100)
          : 100;
  std::thread ticker([&] {
    // Maintenance loop (§4.2): TTL/LRU sweep, idle-connection reaping (C20),
    // EvictSink drain → Adapter::erase_idle_slots (--erase-on-evict, skipping
    // BackendDown notices; the Adapter debounces the calls itself, C11).
    util::TimePoint last_tick{};
    util::TimePoint last_state_save = util::now();  // no eager save at boot
    // M7: last idle-probe attempt per backend — T3-owned like everything
    // else in this loop, never shared, so no lock is even interesting.
    std::map<std::string, util::TimePoint> probe_last;
    for (;;) {
      if (!ticker_sleep(tick_ms)) {
        // §9 graceful-shutdown wake: the instant stop_requested is set (the
        // self-pipe wakes ticker_sleep immediately), latch the Router so
        // queued waiters resolve with Reject::Shutdown → 503 — kernel-side
        // and deterministic, WITHOUT depending on a post-serve() call site
        // (main() keeps its idempotent one for the programmatic stop()
        // path). Runs on T3 — no new thread, join order unchanged (§4.4).
        router.begin_shutdown();
        break;
      }
      const util::TimePoint now = util::now();
      if (opts.tick_interval.count() > 0 && !util::is_indefinite(opts.tick_interval) &&
          now - last_tick < opts.tick_interval)
        continue;
      last_tick = now;
      affinity.sweep(now);  // C12 → EvictSink (C10) + events (C9)
      for (auto& [name, c] : clients) c->reap_idle(now);
      if (opts.erase_on_evict) {
        const auto notices = evicts.drain();
        std::vector<core::BackendId> touched;
        for (const auto& n : notices) {
          if (n.reason == core::EvictReason::BackendDown) continue;  // C11
          if (std::find(touched.begin(), touched.end(), n.backend) ==
              touched.end())
            touched.push_back(n.backend);
        }
        for (const core::BackendId id : touched) {
          if (id >= 1 && id <= adapters.size()) {
            std::string eerr;
            adapters[id - 1]->erase_idle_slots(eerr, now);  // C11: debounced
          }
        }
      }
      // M6b periodic state write (self-tuning.md §6): file I/O happens ONLY
      // here on T3 and in main's post-join shutdown save — never on a
      // request path, never concurrent with itself.
      if (!opts.state_file.empty() && opts.state_save_interval.count() > 0 &&
          !util::is_indefinite(opts.state_save_interval) &&
          now - last_state_save >= opts.state_save_interval) {
        last_state_save = now;
        state.save();
      }
      // M7 measured-tier maintenance (§7.1, decision #39) — ALL of it here
      // on T3: the perf model's two pushes (activity gauge, scoreboard
      // deltas), the /props fingerprint class assignment, and the idle rate
      // probes. Being the SOLE caller of every measured push is what holds
      // O2 across an in-flight probe — structurally, by thread layout, not
      // by a flag (§7.1's app-side hold).
      if (opts.tune == util::TuneLevel::Measured) {
        const bool probe_on = !util::is_indefinite(opts.probe_interval);
        for (const auto& b : router.snapshot(now)) {
          const std::string& name = b.cfg.name;
          perf_model.observe_activity(name, b.active, now);
          const llamacpp::MetricsCache::Entry me = metrics_cache.get(name);
          if (me.state == llamacpp::MetricsCache::State::Ok)
            perf_model.observe_scoreboard(name, me.metrics.output_tokens,
                                          me.metrics.decode_ms, now);
          // Shape pooling by /props fingerprint for backends the operator
          // did NOT class explicitly — an explicit class= also pools the
          // LEVEL prior, was wired at startup, and is never overwritten
          // here. Same fingerprint ⇒ same fitted curve shape (perf.md §3);
          // identical twins are what the fleet actually has.
          if (explicit_class.find(name) == explicit_class.end()) {
            const llamacpp::PropsCache::Entry pe = props_cache.get(name);
            if (pe.state == llamacpp::PropsCache::State::Ok &&
                !pe.props.build_info.empty())
              perf_model.set_measured_class(
                  name,
                  "fp:" + pe.props.build_info + "|" + pe.props.model_alias +
                      "|" + std::to_string(pe.props.n_ctx) + "|" +
                      std::to_string(pe.props.total_slots),
                  false);
          }
          // Idle rate probe: healthy, idle, UNTRUSTED, own cadence. The
          // trust read is a pure projection — asking never changes the
          // answer.
          double ptps = 0.0, psig = 0.0;
          if (!probe_on || !b.healthy || b.active != 0 ||
              perf_model.measured_rate(name, 1, now, ptps, psig))
            continue;
          auto it = adapters_by_name.find(name);
          if (it == adapters_by_name.end()) continue;
          // A box that answered "no such route" to every candidate is NOT asked
          // again (v0.5.2): the attempt that latched it already said why on the
          // bus, and re-asking a permanent question every --probe-interval is
          // noise that buries the traffic. The lookup moved ABOVE the cadence
          // gate to make that check possible — a map find per idle tick is the
          // whole cost of the silence.
          if (it->second->probe_unsupported()) continue;
          util::TimePoint& last = probe_last[name];  // epoch = never
          // attempted (steady_clock's epoch is boot, never a real `now`),
          // so the first idle tick may ask immediately: a warm start is
          // worth one controlled decode.
          if (last != util::TimePoint{} && now - last < opts.probe_interval)
            continue;
          last = now;
          const util::TimePoint t_start = util::now();
          llamacpp::Adapter::ProbeResult pr;
          std::string perr;
          const bool ok =
              it->second->probe_decode(opts.probe_tokens, t_start, util::now(),
                                       pr, perr);
          const util::TimePoint t_probe_end = util::now();
          const int64_t probe_ms = static_cast<int64_t>(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  t_probe_end - t_start)
                  .count());
          // The probe never enters the Pipeline, so it is INVISIBLE to the
          // Router gauge — the active pair (b.active here, re-read after)
          // is the only k=1 witness. A box that took real traffic mid-probe
          // loses the sample rather than poisoning the belief with an
          // unattributed k.
          int active_after = 0;
          for (const auto& s2 : router.snapshot(util::now()))
            if (s2.cfg.name == name) active_after = s2.active;
          if (ok && pr.tokens > 0 && pr.tps > 0.0 && b.active == 0 &&
              active_after == 0) {
            perf::Sample smp;
            smp.tps = pr.tps;
            smp.tokens = pr.tokens;
            smp.k_admit = 1;  // claimed solo by the pair above
            smp.k_end = 1;
            smp.probe = true;  // provenance (M7.1 decision #40): the belief
                               // says WHO told it — this box answered a
                               // question, it did not just live traffic
            perf_model.ingest(name, smp, util::now());
            it->second->note_probe_ok(pr.tokens);
            // The probe FACT on the bus (decision #40): an asked-and-adopted
            // decode. One line per --probe-interval on the console; JSONL
            // carries tps/tokens/ms.
            model.emit(status::EvTuneProbe{name, true, pr.tps, pr.tokens,
                                           probe_ms, std::string()});
          } else {
            if (!ok) {
              util::log(util::LogLevel::Debug, kModule,
                        "measured: probe " + name + " failed: " + perr);
              model.emit(status::EvTuneProbe{name, false, 0.0, 0, probe_ms, perr});
            } else {
              // The decode SUCCEEDED but the sample was discarded — traffic
              // raced the probe (the k=1 witness broke) or the box reported
              // no usable rate. The ledger stays clean; the event says so
              // out loud (an audit that hides its own discards is a
              // brochure) — decision #40.
              model.emit(status::EvTuneProbe{
                  name, false, 0.0, pr.tokens, probe_ms,
                  "sample discarded (probe raced traffic, or no usable rate)"});
            }
          }
          // O2 across the probe window, pushed NOW: the probe's tokens rode
          // the vendor counters while our gauge honestly read 0, so the
          // integrator prices that window at k̄ < 1 and the mass DISCARDS
          // itself by doctrine (attribution first; the probe already told
          // the posterior through O1). Real traffic that raced the probe
          // keeps its honest k̄ in the same window.
          const llamacpp::MetricsCache::Entry me2 = metrics_cache.get(name);
          if (me2.state == llamacpp::MetricsCache::State::Ok)
            perf_model.observe_scoreboard(name, me2.metrics.output_tokens,
                                          me2.metrics.decode_ms, util::now());
        }
        // Transition drain (M7.1 decision #40): the ticker is the ONLY
        // drainer, so every trust crossing and material refit becomes exactly
        // one bus event — the moment it happens, not the moment someone
        // reads the dashboard. The model is the sink: JSONL, SSE and the
        // console line all come from the one record (status.md §5.4 MVC).
        for (const perf::PerfModel::TuneNote& n :
             perf_model.drain_tune_notes(now)) {
          if (std::string_view(n.kind) == "trust")
            model.emit(status::EvTuneTrust{n.backend, n.b, n.v1});
          else
            model.emit(status::EvTuneFit{n.backend, n.b, n.v1, n.v2});
        }
      }
    }
  });
  std::thread health_poller_th([&] {
    // Health-poller ticker: probes are serial and fully bounded by
    // --probe-timeout inside the poller; fine slices keep the accelerated
    // test cadences honest without busy waiting.
    while (ticker_sleep(100)) poller.tick(util::now());
  });

  std::vector<std::unique_ptr<status::View>> views;
  // llmp-spec §9 / status.md §3: --log-json makes stderr the JSONL event
  // stream, REPLACING human console lines (util::log renders JSON records in
  // that mode). ConsoleStatusView writes human lines straight to stderr, so
  // wiring it in JSONL mode would mix non-JSON lines into the stream — the
  // console view is therefore not instantiated when --log-json is set.
  if (!opts.log_json)
    views.push_back(std::make_unique<status::ConsoleStatusView>(
        status::ConsoleStatusView::Config{opts.status_interval, opts.request_log}));
  if (opts.log_json) views.push_back(std::make_unique<status::JsonlEventView>());
  views.push_back(std::make_unique<ShutdownNoticeView>());
  status::ViewThread view_thread(model, std::move(views), util::Duration{250},
                                 util::stop_requested());
  view_thread.start();

  // ---- §1.4 accept loop on the main thread (T1); returns on SIGINT/SIGTERM
  // (util wake pipe) or stop(), then drains workers ≤ 30 s (§4.4 T2) ----
  server.serve(
      [&pipeline](http::Request&& req, http::Server::Sink& sink) {
        pipeline.handle(std::move(req), sink);
      });

  // ---- §1.6 graceful shutdown, §4.4 join order:
  // T1 accept + T2 workers are complete inside serve(); T3 → T4 → T5 last.
  util::stop_requested().store(true);  // covers a programmatic stop() exit too
  // No connection can exist now (the accept loop and every worker are done), and
  // T4/T5 may still pull gauges — drop the pointer so a late pull reports the
  // last true count instead of reading an object that is about to die.
  server_gauge.store(nullptr, std::memory_order_relaxed);
  router.begin_shutdown();             // queued waiters → 503 (§9 latch)
  if (ticker.joinable()) ticker.join();
  if (health_poller_th.joinable()) health_poller_th.join();
  // M6b final state write (§6): workers are drained (serve() returned), so
  // the snapshot captures every request this process ever served. Before the
  // T5 join so a state_write_failed alert still reaches the views.
  if (!opts.state_file.empty()) state.save();
  view_thread.join();  // T5 last: ShutdownNoticeView logs the retirement line
  util::log(util::LogLevel::Info, kModule, "exited cleanly");
  return 0;
}

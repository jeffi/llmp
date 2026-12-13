#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <llmp/core/backend.hpp>
#include <llmp/core/router.hpp>
#include <llmp/http/client.hpp>
#include <llmp/llamacpp/metrics.hpp>
#include <llmp/llamacpp/props.hpp>
#include <llmp/llamacpp/slots.hpp>
#include <llmp/json/json.hpp>
#include <llmp/status/events.hpp>
#include <llmp/util/log.hpp>
#include <llmp/util/options.hpp>
#include <llmp/util/time.hpp>

namespace llmp::llamacpp {

using core::BackendId;  // spec writes BackendId unqualified (llmp-spec §5)

// NOTE(m0): forward-declared for HealthPoller's ctor (spec lists it after).
class ModelRegistry;

struct SlotInfo { int64_t id; std::string state;
                  int64_t n_ctx=0, n_prompt=0, n_cache=0, n_predict=0;
                  bool cache_prompt=false; std::string prompt_id;
                  // state derived from `is_processing`, whose vocabulary covers
                  // ONLY the prefill phase (see adapter.cpp) — a decoding slot
                  // reads "idle" there, so consumers must know the difference.
                  bool prefill_only=false; };

class Adapter {                    // per-backend
 public:
  // Shared body of get_slots()/read_slots()/erase_idle_slots(): distinguishes
  // 501 (feature absent — a fact about the backend) from a failed read (a fact
  // about right now). Public because the KV panel needs that difference.
  enum class SlotsRead { Ok, Unsupported, Failed };

  // The /props read's tri-state (v0.4). Its own type rather than SlotsRead
  // because the "feature absent" status code differs: /slots says 501 (the
  // route exists, the flag was not passed) while a server with no /props at
  // all says 404 (stock llama.cpp). Both latch; reading the wrong one would
  // keep probing a server that has already told us the answer.
  enum class PropsRead { Ok, Unsupported, Failed };

  // The /metrics read's tri-state (v0.4). "Feature absent" here has a third
  // witness beyond 404/501: a stock llama.cpp built --metrics answers
  // Prometheus TEXT, and a text/plain body is not the JSON document this
  // reader reads — a fact about the backend, latched like the rest.
  enum class MetricsRead { Ok, Unsupported, Failed };

  Adapter(BackendId, http::Client&, status::StatusSink* = nullptr,
          util::LogLevel = util::LogLevel::Info);
  // health + models (called by the health-poller thread): ALL control-plane
  // calls in this module go through http::Client::probe / probe_post — a
  // DEDICATED (non-pooled) connection bounded end-to-end by Config::probe_timeout
  // (← --probe-timeout, default 5 s). They NEVER ride the keep-alive pool nor
  // inherit the 600 s non-stream REQUEST read timeout (§8).
  bool probe_health(util::TimePoint now, std::string& err);   // GET /health
  std::optional<std::vector<std::string>> refresh_models(std::string& err);
  // slots (observability + optional cleanup):
  std::optional<std::vector<SlotInfo>> get_slots(std::string& err);   // 501 → nullopt, not an error state
  // Tri-state slot read (v0.3, --ui-slots): a caller that has to EXPLAIN an
  // empty KV panel needs to tell "this llama-server has no slot endpoint" from
  // "the read failed", which an optional cannot express. Same dedicated
  // probe-class connection and --probe-timeout bound as everything else here.
  // A 501 is recorded on the adapter (stop attempting, §3) exactly as
  // erase_idle_slots does; it emits no alert here — the panel says so instead.
  SlotsRead read_slots(std::vector<SlotInfo>& out, std::string& err);
  // optional eviction cleanup (--erase-on-evict, default OFF): erases IDLE
  // slots showing cached content (n_cache > 0 || n_prompt > 0; both absent →
  // erase every idle slot). NEVER processing/paused. Failures reported via
  // EvAlert{erase_failed}, never propagated to routing state.
  int erase_idle_slots(std::string& err, util::TimePoint now);
  // gauges (pulled by StatusModel, llmp-spec §5.5 C18):
  uint64_t erase_count() const;    // successful erase actions
  util::TimePoint last_erase() const;

  // Backend identity (v0.4, llmp-spec §5.3 `props`): GET /props, tolerant read
  // of a NON-standard shape (the live fleet's /props is a rewritten wrapper's
  // document, stock llama.cpp has none). Same dedicated probe connection and
  // --probe-timeout bound as every control-plane call here. Absent fields keep
  // Props's sentinels — the read never answers for a field the backend did
  // not send, and `chat_template` (94% of the body) is never copied out. A
  // 404/501 is the backend saying it has no /props: PropsRead::Unsupported,
  // recorded on the adapter so the poller stops asking (same latch discipline
  // as read_slots). The poller fetches once per healthy epoch — see props.hpp.
  PropsRead read_props(Props& out, std::string& err);

  // Backend scoreboard (v0.4, --ui-backend-metrics, default OFF): GET
  // /metrics, a TOLERANT read of a NON-standard JSON document (the live fleet
  // answers it from a rewritten wrapper; measured ~15 KB, of which only
  // live+totals+conversation_cache are kept — metrics.hpp says what each
  // kept field is and why the rest is dropped at this boundary). A 404/501,
  // or a 200 whose body is not a JSON object (a --metrics stock llama.cpp
  // answers Prometheus text), is PropsRead's Unsupported cousin with a third
  // witness: this backend will not answer this question, latch it. A
  // timeout/500/garbage-JSON is Failed and never latches.
  MetricsRead read_metrics(BeMetrics& out, std::string& err);

  // M7 idle rate probe (llmp-spec §7.1, decision #39; amended v0.5.2 to
  // discover its route): a synthetic `tokens`-token decode, riding the SAME
  // dedicated-connection + --probe-timeout doctrine as health/erase/metrics —
  // the measured tier's way to re-open trust on an idle, untrusted box.
  //
  // WHICH route asks is a fact about the BACKEND, so it is DISCOVERED, not
  // assumed: the probe is the one request llmp writes itself (a proxied
  // request's path is the client's, relayed verbatim — §8's prefix-join is
  // identity in v1), and llama.cpp's route table is not one table. The ladder
  // is /completion → /v1/completions → /v1/chat/completions, ordered by what
  // the ask COSTS: the legacy control-plane route decodes a raw prompt with no
  // template and no conversation; the OpenAI completion route is the same ask
  // on the modern surface; the chat route is the one llmp's real traffic
  // already proved answers, at the price of a templated prefill and a synthetic
  // conversation parked in one slot. The first route to ANSWER is latched, so
  // a fleet pays the ladder once, ever; the body shape follows the route
  // (`prompt` + `n_predict`, `prompt` + `max_tokens`, `messages` +
  // `max_tokens` — and no `model` field, because llama.cpp defaults to the
  // loaded model and REJECTS a name it does not know, so a guessed alias would
  // fail for a reason that has nothing to do with routes).
  //
  // Only a "no such route" answer (404/405/501) advances the ladder: a
  // transport failure or a 400/500 means the box is there and said no, and
  // asking twice more on three more dedicated connections would price a wedged
  // backend at 3 × --probe-timeout for a fact the first answer already gave.
  // When EVERY route says "no such route" the latch below is set.
  //
  // The answer's accounting is preferred over the wall clock: llama.cpp's
  // legacy route says `timing`, every modern shape says `timings`, and either
  // is the box's OWN decode window (wall also prices connect + prefill). With
  // no usable timings the caller-supplied wall window is the fallback (started/
  // ended injected — this class reads no clock), priced by the tokens the box
  // REPORTS it decoded (`usage.completion_tokens`) rather than the tokens we
  // asked for: on the chat route `max_tokens` is a cap, and a model that stops
  // early decoded 4, not 32. The probe NEVER enters the Pipeline: it is
  // control-plane traffic, invisible to the Router's active gauge (the caller
  // claims k=1 through an active pair).
  struct ProbeResult {
    double tps = 0.0;      // reported decode rate (timing preferred, wall fallback)
    int64_t tokens = 0;    // tokens the box says it decoded
    double wall_s = 0.0;   // the injected wall window of the transaction
  };
  bool probe_decode(int tokens, util::TimePoint started, util::TimePoint ended,
                    ProbeResult& out, std::string& err);

  // Probe ledger for §5.3 `probing` (pulled by the gauge like erase_count,
  // but ATOMIC: the ticker writes and the status thread reads — the latches
  // above set the pattern, the plain uint64s above are legacy). requests
  // counts every attempt inside probe_decode (a transport failure is still
  // an attempt the operator should see) — and an ATTEMPT is one ASK, not one
  // POST: the ladder may put up to three routes to a single question, and
  // "how many times did llmp try to measure this box" is the number the ledger
  // is for. ok/tokens are noted by the CALLER
  // only when it could claim the k=1 window and fed the sample to perf —
  // ok ≤ requests, and the gap is the raced-or-failed probes.
  uint64_t probe_requests() const {
    return probe_requests_.load(std::memory_order_relaxed);
  }
  uint64_t probe_ok() const { return probe_ok_.load(std::memory_order_relaxed); }
  uint64_t probe_tokens() const {
    return probe_tokens_.load(std::memory_order_relaxed);
  }
  void note_probe_ok(int64_t tokens) {
    probe_ok_.fetch_add(1, std::memory_order_relaxed);
    probe_tokens_.fetch_add(static_cast<uint64_t>(tokens),
                            std::memory_order_relaxed);
  }
  // The "no probeable route here" latch (v0.5.2): set when EVERY candidate route
  // answered 404/405/501 to the probe — a fact about the backend, so one-way and
  // process-lifetime exactly like the /props and /metrics latches above. The
  // measured tier's ticker reads it BEFORE the cadence gate and stops asking:
  // a permanent answer does not deserve a question every --probe-interval, and
  // an operator reading four 404s a minute cannot see the traffic.
  bool probe_unsupported() const {
    return probe_unsupported_.load(std::memory_order_relaxed);
  }

 private:
  // NOTE(M4): PUBLIC surface byte-identical to the frozen stub except for
  // read_slots()/SlotsRead (v0.3, KV panel); everything below is private state +
  // helpers (house style: router.hpp NOTE(M3)).
  // HealthPoller reads sink_ to emit EvAlert{probe_iteration_overrun}: the
  // frozen HealthPoller ctor takes no StatusSink (llamacpp.md §2), so the
  // per-adapter sink is the only wired path to the console — the poller uses
  // the first non-null one. Resolved ambiguity, reported.
  friend class HealthPoller;

  // Shared body of get_slots()/erase_idle_slots(); *http_status receives the
  // status line when a response arrived (0 on transport failure) so the erase
  // path can distinguish 501 (feature unavailable) from plain failures.
  SlotsRead read_slots(std::vector<SlotInfo>* out, int* http_status,
                       std::string& err) const;

  // The 501 latch, read and written through these so the memory order is stated
  // once, beside the member, instead of at four call sites.
  bool slots_unsupported() const {
    return slots_unsupported_.load(std::memory_order_relaxed);
  }
  void note_slots_unsupported() {
    slots_unsupported_.store(true, std::memory_order_relaxed);
  }

  // The /props 404/501 latch (v0.4): same one-way bit, same relaxed reasoning
  // as slots_unsupported_ — one legal transition, a missed sighting costs one
  // fetch per process life at worst, and no ordering with other state means
  // anything.
  bool props_unsupported() const {
    return props_unsupported_.load(std::memory_order_relaxed);
  }
  void note_props_unsupported() {
    props_unsupported_.store(true, std::memory_order_relaxed);
  }

  // The /metrics "this server will not answer in JSON" latch (v0.4): same
  // one-way bit, same relaxed reasoning as the two above.
  bool metrics_unsupported() const {
    return metrics_unsupported_.load(std::memory_order_relaxed);
  }
  void note_metrics_unsupported() {
    metrics_unsupported_.store(true, std::memory_order_relaxed);
  }

  BackendId id_;
  http::Client& client_;
  status::StatusSink* sink_;
  util::LogLevel level_;
  uint32_t consecutive_fails_ = 0;   // §3: "3 consecutive" in probe err text
  uint64_t erase_count_ = 0;
  util::TimePoint last_erase_{};
  util::TimePoint last_erase_attempt_{};
  bool has_erase_attempt_ = false;   // attempt-time valid (t0 is a legal now)
  // 501 seen: warn-once, stop attempting (§3). ATOMIC because v0.3 gave it a
  // second owner: the erase path writes it on the maintenance ticker (T3) and
  // the KV panel writes it on the health poller (T4), and each reads what the
  // other latched — with --ui-slots on by default, --erase-on-evict and the panel
  // race this flag on any build that enables both. Relaxed is enough: it is one
  // bit whose only legal transition is false→true, so no ordering with any other
  // state is meaningful, and a missed sighting costs one probe.
  std::atomic<bool> slots_unsupported_{false};
  // /props "this server has no /props" latch (v0.4). Written by the health
  // poller (T4) on a 404/501 and read by it before each epoch's first fetch —
  // a single writer today, made atomic for the same reason the slot latch was
  // (a second owner only has to appear for the bit to be a race).
  std::atomic<bool> props_unsupported_{false};
  // /metrics "this server does not speak JSON metrics" latch (v0.4). Written
  // and read by the health poller (T4) today; atomic for the same reason the
  // other two are.
  std::atomic<bool> metrics_unsupported_{false};

  // M7 probe ledger (see the public getters): T3 writes, status thread reads.
  std::atomic<uint64_t> probe_requests_{0}, probe_ok_{0}, probe_tokens_{0};
  // Which entry of adapter.cpp's kProbeRoutes this backend answers on (v0.5.2).
  // Written and read by T3 (the maintenance ticker is the probe's only caller),
  // atomic for the same reason the latches above are: a second owner only has to
  // appear for the plain int to be a race. It is a WITNESS of where to ask, never
  // an input to whether to ask — the trust gate that decides that is perf's.
  std::atomic<int> probe_route_{0};
  // "This build answers no probeable route" latch — see the public getter.
  std::atomic<bool> probe_unsupported_{false};

  // NOTE(M4): debounce window = 1 s = the util::Options::tick_interval DEFAULT;
  // the frozen ctor injects no Options, and the app's maintenance ticker calls
  // erase_idle_slots at that cadence anyway (app-integration §1.3). "At most
  // once per tick_interval" (§3) is therefore enforced with the pinned default.
  static constexpr util::Duration kEraseDebounce{1000};
};

class HealthPoller {               // drives probes for all backends on a ticker
 public:
  HealthPoller(std::vector<Adapter*>&, core::Router&, ModelRegistry&,
               const util::Options&);
  void tick(util::TimePoint now);  // called by the maintenance ticker thread;
                                   // own class holds no thread (testability)
                                   // — feeds Router::on_health (C14) and
                                   // ModelRegistry::update (C15)
  // Dual cadence (llmp-spec §7.4): Healthy probed every --health-interval,
  // Unhealthy every --offline-probe-interval; all probed once at startup;
  // --health-interval 0 disables probing (backends start Healthy). Probes run
  // SERIALLY, each fully bounded by --probe-timeout; an iteration overrunning
  // --health-interval emits EvAlert{probe_iteration_overrun} once per
  // down→overrun transition.

  // KV slot detail (v0.3, --ui-slots): polls GET /slots per Healthy backend on
  // --ui-slots-interval into a caller-owned cache. NOT WIRED UNLESS SET: with no
  // cache the poller never touches /slots, which is what --no-ui-slots and every
  // pre-v0.3 test get. The cache is read by the /stats gauge pull (C18), so this
  // thread is the only writer and a wedged backend can only ever make the panel
  // stale, never block a reader.
  void set_slots_cache(SlotsCache* cache) { slots_ = cache; }

  // Backend identity (v0.4): fetches GET /props per backend ONCE per healthy
  // epoch — at first health, then again on each down→up transition, because a
  // restart can change every field and a steady poll would re-pay 11 KB for
  // facts that do not move (props.hpp). Same NOT-WIRED-UNLESS-SET contract as
  // the slots cache, same single-writer/C18-reader shape. A config `slots=N`
  // that disagrees with the backend's own `total_slots` is CARRIED in the entry
  // and rendered by the dashboard beside the rest of the card; it is not an
  // alert kind (v0.4.1) — only /props can say the process disagrees with the
  // config, and the operator who wants that reading is already looking at the
  // card. The disagreement never touches routing.
  void set_props_cache(PropsCache* cache) { props_ = cache; }

  // Backend scoreboard (v0.4, --ui-backend-metrics default OFF): polls GET
  // /metrics per Healthy backend on --ui-backend-metrics-interval into a
  // caller-owned cache. Slots' contract exactly: NOT WIRED UNLESS SET and
  // flag-gated (metrics_polling()), so a default build never speaks
  // /metrics — the fleet's stdlib server costs one fresh connection per
  // poll and 15 KB of ungzipped bytes, and that is a bill the operator
  // opts into, never one incurred silently.
  void set_metrics_cache(MetricsCache* cache) { metrics_ = cache; }

 private:
  // One --ui-slots pass. Runs AFTER the health/models work and is deliberately
  // OUTSIDE the probe_iteration_overrun measurement: that latch answers "is a
  // health probe wedged?", and folding a second, faster-cadence poll into the
  // timed window would trip it on KV polling alone. `probed` is the snapshot
  // taken AFTER this tick's probes — see poll_slots()'s definition for why.
  void poll_slots(util::TimePoint now,
                  const std::vector<core::Router::BackendStats>& probed);

  // One /props pass (v0.4): fetches the identity for every Healthy backend
  // whose epoch-fetch is still open. Like poll_slots it runs AFTER the health
  // work on the fresh snapshot, and a fetch failure is strictly a panel/
  // console fact — it never feeds the Router.
  void poll_props(util::TimePoint now,
                  const std::vector<core::Router::BackendStats>& probed);

  // One /metrics pass (v0.4, --ui-backend-metrics): reads the scoreboard for
  // every Healthy backend whose interval is due. Same tail-of-tick position
  // and same overrun-latch exemption as the other two polls — it has its own
  // cadence, and its bytes must never be able to announce a wedged health
  // probe.
  void poll_metrics(util::TimePoint now,
                    const std::vector<core::Router::BackendStats>& probed);


  // NOTE(M4): PRIVATE state/helpers only — frozen public surface unchanged.
  // NOTE(M4): adapters_[i] ↔ BackendId i+1 ↔ opts_.backends[i]: BackendRegistry
  // assigns ids 1-based in Options order (backend.hpp NOTE(M3)) and the app
  // builds one Adapter per backend in that same order (app-integration §1.2).
  // The frozen ctor carries no id list, so positional identity is the contract.
  struct PerBackend {
    bool probed_once = false;
    util::TimePoint probe_at{};          // last probe (slow-cadence anchor)
    util::TimePoint next_due{};          // health probe schedule (dual cadence)
    bool models_done = false;
    util::TimePoint next_models_due{};   // every health_interval * 4 (§3)
    // --ui-slots: next KV poll due (0 ⇒ poll at startup) and the 501 latch —
    // a backend without a slot endpoint is asked exactly once, ever.
    util::TimePoint next_slots_due{};
    bool slots_unsupported = false;
    // ---- v0.4 /props: one fetch per healthy epoch (consumed even when the
    // read failed — a 500-on-GET is a fact for this epoch, retried at the
    // next down→up, never hammered per tick).
    bool props_fetched = false;
    // ---- v0.4 /metrics (--ui-backend-metrics): the polled cadence and the
    // unsupported latch, exactly the slots pair above.
    util::TimePoint next_metrics_due{};
    bool metrics_unsupported = false;
  };
  void emit_alert(const char* code, const std::string& detail);
  status::StatusSink* alert_sink() const;  // first adapter carrying a sink

  std::vector<Adapter*>& adapters_;
  core::Router& router_;
  ModelRegistry& models_;
  const util::Options& opts_;
  std::vector<PerBackend> state_;
  bool trust_applied_ = false;           // --health-interval 0: Healthy once
  bool overrun_latched_ = false;         // one alert per down→overrun cycle
  SlotsCache* slots_ = nullptr;          // --ui-slots KV panel cache (caller owns)
  PropsCache* props_ = nullptr;          // v0.4 backend identity cache (caller owns)
  MetricsCache* metrics_ = nullptr;      // --ui-backend-metrics cache (caller owns)

  // --ui-slots with somewhere to put the answer. validate() already forces
  // --ui-slots-interval > 0 and non-inf, so the flag is the whole decision; a
  // cache-free caller (every pre-v0.3 test, and --no-ui) never sees /slots
  // traffic at all.
  bool slots_polling() const { return slots_ != nullptr && opts_.ui_slots; }

  // The /metrics gate (v0.4), same two-key lock as above: a cache handed out
  // AND the flag on. Default off means a default build never speaks /metrics.
  bool metrics_polling() const {
    return metrics_ != nullptr && opts_.ui_backend_metrics;
  }
};

// Model registry for /v1/models aggregation (union of backends' model ids with
// their aliases; first-seen backend wins for duplicate ids):
class ModelRegistry {
 public:
  void update(BackendId, std::vector<std::string> model_ids);
  json::Value oai_models_document() const;

 private:
  // NOTE(M4): PRIVATE state only — frozen public surface unchanged. Union of
  // every backend's ids, deduplicated, in FIRST-SEEN order (§2 comment);
  // owners_ tracks which backend reported each id so an id survives until its
  // last reporter drops it (a refresh failure never calls update → stale
  // document kept, llamacpp §3).
  // NOTE(M4): created = "llmp start epoch" (§3): the frozen class exposes no
  // ctor, so the epoch is captured lazily on the first update() — the app's
  // startup probe calls update within the first poller tick, which is the
  // startup moment for every practical purpose.
  std::vector<std::string> order_;   // first-seen order of ids (dedup'd)
  std::map<std::string, std::set<BackendId>> owners_;
  int64_t start_epoch_ = 0;
};

}  // namespace llmp::llamacpp

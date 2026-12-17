# Module — core

Depends on: `util`, `json`, `status` (emitter interface only; llmp-spec §10). **Pure logic — no sockets, no threads started here, no
`util::now()` calls** (clocks injected via `TimePoint now` parameters so every
test runs on a fake clock). This module IS the product's brain.

## 1. Public API (frozen signatures)

### `<llmp/core/backend.hpp>`
```cpp
namespace llmp::core {
using BackendId = uint32_t;
enum class HealthState { Unknown, Healthy, Unhealthy };   // llmp-spec §7.4
struct Backend {                    // fields guarded by Router::mtx_ (L3)
  BackendId id; util::BackendOpt cfg;
  int active = 0;
  HealthState health = HealthState::Unknown;
  util::TimePoint last_ok, last_used, down_since;
  std::string last_error;
  std::optional<std::string> warm_holder;   // session whose cache lives here
  util::TimePoint warm_since;               // refreshed at admit AND release (§7.1)
  int queued_hint = 0;                      // M6d load tier: bound-FIFO depth
                                            // stamped by Router in best_locked
                                            // (scoring pass only, under L3)
  bool healthy() const { return health == HealthState::Healthy; }
};
class BackendRegistry {             // built once from Options.backends
 public:
  explicit BackendRegistry(const util::Options&);
  std::span<Backend* const> all();
  Backend* by_name(std::string_view);
  Backend* by_id(BackendId);
  int total_slots() const;
};
}
```

### `<llmp/core/digest.hpp>`
```cpp
struct PromptDigest {               // see llmp-spec §5.2 + §6
  std::string canonical;
  util::Hash2 full;
  std::vector<util::Hash2> chain;   // checkpoints at prefix_block boundaries
  size_t depth() const;
};
// Builds digest from parsed request body + prefix_block size.
PromptDigest make_digest(const json::Value& body, size_t prefix_block);
std::string  session_id_for_digest(const PromptDigest&);  // "p<full.a hex>"
// M6d: resolve-hit depth → shared-prefix BYTES (§7.1 load tier): chain
// values sit at exact B_eff multiples (#28), so depth·B_eff — full depth ⇒
// the whole canonical text.
size_t hit_bytes_for(const PromptDigest& d, size_t depth, size_t prefix_block);
```

### `<llmp/core/session.hpp>`
```cpp
struct SessionKey {                    // home for the type referenced by
  std::string id;                      // RouteRequest (standalone header);
  // id always "p<full.a hex>" — derived, never client-declared (§6.4)
};
```

### `<llmp/core/affinity.hpp>`
```cpp
struct Binding { std::string session_id; BackendId backend;
                 util::Hash2 digest_full; std::vector<util::Hash2> chain;
                 util::TimePoint last_seen; int refs = 0; };
enum class EvictReason { Ttl, Lru, BackendDown };
struct EvictNotice { std::string session_id; BackendId backend; EvictReason reason; };
using EvictSink = std::function<void(EvictNotice)>;
// Non-blocking contract (llmp-spec §5.5 C10): the app-injected sink pushes to
// its own bounded queue; AffinityIndex may call it while holding its lock.

class AffinityIndex {               // one lock inside (documented)
 public:
  struct Config { util::Duration session_ttl; size_t max_bindings; };
  explicit AffinityIndex(Config, status::StatusSink* = nullptr,
                         EvictSink = {});   // emits EvSessionBound/EvSessionEvicted;
                                            // delivers every notice via EvictSink
  void index(std::string_view session_id, const PromptDigest&, BackendId,
             util::TimePoint now);            // bind or refresh deepest checkpoint
      // M6f: STATE-FILE RESTORE enters here too — the app synthesizes a
      // PromptDigest{full,chain} from the persisted hashes (canonical is
      // NEVER read by index(), only full+chain), so a restored binding is
      // indistinguishable from a live one. Reload does NOT bypass the TTL:
      // an entry already aged past --session-ttl is dropped before this call.
  struct Hit { BackendId backend; std::string session_id;
               size_t depth = 0; };  // M6d: leading checkpoints of the
                                     // QUERIED digest that matched
  std::optional<Hit> resolve(const PromptDigest&, util::TimePoint now);
      // deepest-hit rule + ambiguity resolution (llmp-spec §6.2)
  void touch(std::string_view session_id, util::TimePoint);
  void add_ref/drop_ref(std::string_view session_id);
  void sweep(util::TimePoint now);            // TTL + LRU cap → EvictSink
  void evict_backend(BackendId, util::TimePoint);
      // reason BackendDown; called by Router on Healthy→Unhealthy (cache is gone);
      // notices go to the same EvictSink — nothing is lost regardless of caller
  size_t size() const;      // M6e fix: const READERS hold the same leaf
  // for /stats:             // lock as writers (TSan caught the unlocked
  template <class Fn> void for_each(Fn&&) const;   // fn(const Binding&)
      // gauge read racing index()/sweep()). fn runs UNDER the lock and
      // must not call back into the index.
};
```

### `<llmp/core/policy.hpp>`
```cpp
struct ScoredBackend { BackendId id; double score; };
class SelectionPolicy {
 public:
  virtual ~SelectionPolicy() = default;
  // Affinity target if resolvable (nullptr = none). Default impl uses index.
  virtual BackendId affinity_target(const RouteRequest&) const = 0;
  // M6d: resolution WITH hit depth (load tier's prefill input). Default =
  // affinity_target + depth 0. The Router calls THIS once per decision and
  // stamps RouteRequest.affinity (incl. hit_bytes) before scoring (§7.1).
  virtual AffinityInfo affinity_info(const RouteRequest&) const;
  virtual double score(const Backend&, const RouteRequest&) const = 0;
      // §7.1 formula; returns -1.0 for "not a candidate"
  // M7.1 placement audit (llmp-spec §5.4/§7.1, decision #40): WHERE score()
  // got this candidate's rate at k_after. 0 = "this tier does not explain
  // itself" (EVERY tier below `measured` — their stamps stay empty and their
  // records byte-frozen), 1 = hot bin, 2 = trusted posterior, 3 = cold prior.
  // PURE like score() (core.md §2): it re-derives from the same oracle reads,
  // mutates nothing, and its answer can never feed back into placement — a
  // score() that stamped from hidden state would be the purity violation this
  // separate read exists to avoid.
  virtual int price_source(const Backend&, int /*k_after*/) const { return 0; }
  // M7 (llmp-spec §7.1 migration note, decision #39): the bound-session veto
  // seam. The Router calls it in the bound direct-admit branch under L3 after
  // stamping queued_hint, and admits to the returned id (re-validating health
  // and slots first); a different id is a migration — the binding follows
  // service like on a spill. DEFAULT returns `bound`: every tier below
  // `measured` is behavior-identical. Non-const on purpose (the measured tier
  // keeps dwell/cooldown witnesses here, mutated only under L3) — unlike
  // score(), which stays pure by contract.
  virtual BackendId migration_target(const RouteRequest&,
                                     std::span<Backend* const>,
                                     BackendId bound) { return bound; }
};
class StaticWeightPolicy : public SelectionPolicy {
 public:
  StaticWeightPolicy(const AffinityIndex&, const util::Options&);
  ...
 protected:
  // M6c (llmp-spec §7.1): the §7.1 "speed(b)" prior, factored out so the
  // speed tier swaps ONLY the prior's source — one formula implementation.
  virtual double static_hint(const Backend& b) const { return b.cfg.speed; }
  // M6d shared building blocks (LoadPolicy reuses filter + warm multiplier
  // verbatim — one source of truth for §7.1). M6e: the multiplier is virtual
  // so the cache tier drops the BINARY penalty exactly where its arithmetic
  // prices the stay-warm vs move trade.
  static bool candidate_ok(const Backend&, const RouteRequest&);
  virtual double warm_factor(const Backend&, const RouteRequest&) const;
};
// M6c speed tier: hot measured tps@1 replaces the hint; cold/declining
// source ⇒ exact static formula. The source interface lives here so core
// stays dependency-free; the app adapts perf::PerfModel (perf.md §5).
class MeasuredSpeedSource {
 public:
  virtual ~MeasuredSpeedSource() = default;
  // true ONLY for a hot estimate (§7.1 fallback contract). Short leaf read;
  // score() runs under L3 — never call back into core from here.
  virtual bool measured_tps(std::string_view backend_name,
                            double& out) const = 0;
};
class TunedPolicy : public StaticWeightPolicy {
 public:
  TunedPolicy(const AffinityIndex&, const util::Options&,
              const MeasuredSpeedSource*);  // nullptr ⇒ identical to base
};
// M6d load tier inputs: hot-gated reads for the predicted-time formula
// (llmp-spec §7.1 load tier). false ⇒ "no trustworthy estimate" — the
// policy substitutes documented priors; all-cold is §7.1 bit-identical.
// M7: rate_estimate is NOT pure-virtual — existing fakes and callers compile
// and behave unchanged (default false = "no posterior", the measured tier
// then runs load/cache scoring verbatim).
// #41: prefill_floor is defaulted for exactly the same reason — default
// false IS the freeze: every existing fake and every tier below measured
// compiles and behaves exactly pre-#41.
struct RateEst { double tps = 0.0;    // posterior mean carried through the
                                       // fitted concurrency ratio at k
                 double sigma_log = 0.0; };  // posterior std of ln-rate; the
                                       // policy turns it into optimism
class PlacementOracle {
 public:
  virtual ~PlacementOracle() = default;
  virtual bool tps_at(std::string_view backend, int k, double& out) const = 0;
  virtual bool prefill_tps(std::string_view backend, double& out) const = 0;
  virtual bool gen_tokens(double& out) const = 0;  // deployment-wide
  // M7 measured tier (§7.1): true ONLY under the trust gate (n_eff ≥ 5 with
  // the Schmitt band, last observation ≤ 300 s). Short leaf read (L9), same
  // contract as tps_at.
  virtual bool rate_estimate(std::string_view backend, int k,
                             RateEst& out) const { return false; }
  // #41 measured tier (llmp-spec §7.1 prefill floor): the backend's per-turn
  // prefill FLOOR in SECONDS — the part of prompt_ms that is NOT proportional
  // to the uncached length (cache lookup, batch admission, first token).
  // True ONLY for a trustworthy fit, gated SEPARATELY from and harder than
  // the prefill_tps gate (a level the score CHARGES needs more evidence than
  // a rate it divides by); a negative fit never answers true. Short leaf read
  // (L9). DEFAULT false = "floor unknown" = today's arithmetic.
  virtual bool prefill_floor(std::string_view backend, double& out_s) const {
    (void)backend; (void)out_s; return false;
  }
};
class LoadPolicy : public StaticWeightPolicy {
 public:
  LoadPolicy(const AffinityIndex&, const util::Options&,
             const PlacementOracle*);  // nullptr ⇒ identical to base
 protected:
  // M7: the tps(k|b) line of §7.1 factored out verbatim (hot bin else
  // speed/k) so the measured tier overrides ONLY the cold-bin rate source.
  virtual double tps_for(const Backend&, int k_after) const;
  // #41: the per-turn prefill floor added to t_pre inside the EXISTING
  // `prefill_hot && digest non-empty` block — so "prefill rate cold ⇒ no
  // floor either" is structural, not a rule to remember, and the floor is
  // charged even at uncached_tok == 0 (a full hit still spends it). Default
  // 0.0 IS the freeze: `x + 0.0 == x` for every finite t_pre (IEEE round-to-
  // nearest), and the full-hit `t_pre == 0.0` pure-rate shortcut survives
  // (0.0/pt + 0.0 stays +0.0). The only override anywhere is MeasuredPolicy's.
  virtual double prefill_floor_s(const Backend&, const RouteRequest&) const {
    return 0.0;
  }
};
// M6e cache tier (llmp-spec §7.1, self-tuning.md §17): load scoring, with
// the binary warm penalty dropped ONLY where the stay-warm vs move trade is
// priced for this request↔candidate pair (digest + hot prefill_tps + hot
// tps@k_after on THAT candidate + chain-hit-on-this-candidate or a bound-
// overflow spill). Anything unpriced ⇒ §7.1 penalty verbatim (cold doctrine:
// empty model ⇒ scores identical to LoadPolicy, bit-identical).
class CachePolicy : public LoadPolicy {
 public:
  using LoadPolicy::LoadPolicy;
 protected:
  // PROTECTED + VIRTUAL (#41 — promoted for MeasuredPolicy's tightening;
  // this tier's ANSWER, i.e. the function body, is frozen): true iff the
  // stay-warm/move trade is priced for THIS pair. test_cache_policy pins
  // that a CachePolicy instance's escape, the ×4 exactness and the unpriced
  // neighbour are byte-identical with a floor unknown AND answered —
  // tune=cache cannot know the floor exists.
  virtual bool arithmetic_covers(const Backend&, const RouteRequest&) const;
 private:
  double warm_factor(const Backend&, const RouteRequest&) const override;
};
// M7 measured tier (llmp-spec §7.1, decision #39): cache scoring with the
// posterior filling COLD bins (hot bins stay verbatim), the uncertainty
// multiplier exp(0.5·σ_log) on posterior-sourced candidates only (anti-exile;
// all-cold ⇒ no trusted estimate anywhere ⇒ bit-identical §7.1 — the lower
// tiers' doctrine survives unamended), and the migration veto behind
// migration_target (sustained --migrate-margin over --migrate-dwell, out of
// --migrate-cooldown). Stateless w.r.t. scoring; dwell/cooldown witnesses are
// bounded (LRU cap 1024 sessions).
// #41 (decision #41) adds the prefill FLOOR at this tier only: t_pre becomes
// uncached/prefill_tps + prefill_floor when the oracle knows the floor, and
// the §7.1 warm penalty is priced away only when the floor is known too —
// half-priced trades do not get to drop the penalty here (llmp-spec §7.1).
struct MigrationConfig { double margin = 1.25;   // ≤ 1.0 disables the veto
                         util::Duration dwell = std::chrono::seconds(45);
                         util::Duration cooldown = std::chrono::seconds(600); };
class MeasuredPolicy : public CachePolicy {
 public:
  MeasuredPolicy(const AffinityIndex&, const util::Options&,
                 const PlacementOracle*, MigrationConfig);
  double score(const Backend&, const RouteRequest&) const override;
  // The audit stamp's `via` (decision #40): the same branch walk tps_for takes,
  // answering where the winner's k-priced rate CAME FROM. Re-reads the oracle
  // (L9 leaf reads), pure, never feeds placement.
  int price_source(const Backend&, int k_after) const override;
  BackendId migration_target(const RouteRequest&,
                             std::span<Backend* const>,
                             BackendId bound) override;
 private:
  double tps_for(const Backend&, int k_after) const override;
  // #41: the floor rides t_pre only when the oracle vouches for it — unknown,
  // absent or negative ⇒ 0.0, this tier's pre-#41 arithmetic (a floor must
  // never subsidise moving). And the escape needs BOTH halves of the trade
  // measured: CachePolicy's conditions AND a known floor; the spill door of
  // covers rides the same gate, since it is one gate with two doors.
  double prefill_floor_s(const Backend&, const RouteRequest&) const override;
  bool arithmetic_covers(const Backend&, const RouteRequest&) const override;
};
```

### `<llmp/core/router.hpp>`
```cpp
struct RouteRequest { SessionKey session; const PromptDigest* digest;
                      std::string_view model; util::TimePoint now;
                      std::vector<BackendId> exclude;  // retry blacklist (§7.3)
                      AffinityInfo affinity = {}; };   // M6d scoring-view
// annotation stamped by the Router under L3 just before the selection loop
// (from ONE affinity_info() resolve + hit_bytes_for); callers leave {0} and
// static/speed policies never read it — v0.1.1 behavior unchanged.
struct AffinityInfo { BackendId backend = 0;  // 0 = no hit
                      size_t hit_depth = 0;   // leading checkpoints matched
                      size_t hit_bytes = 0; };  // depth → bytes (Router-stamped)
// M6e: true while scoring the spill candidates of a BOUND backend that is
// full (cache-tier gating; stamped by the Router, Spill branch only).
// RouteRequest gains: bool bound_overflow = false;
enum class Reject { QueueTimeout, NoHealthyBackend, Shutdown, BoundFull };
// BoundFull: at-enqueue policy rejection (§7.2; llmp-spec §5.2)

// M7.1 placement audit (llmp-spec §5.4 `start.tune`, decision #40): what a
// DECISION knew, filled by `best_locked` as a read-only byproduct while L3 is
// held and carried out on the Lease so the proxy can put it on the `start`
// event. Selection never consults it: the candidate filter, the score calls and
// the tie-break chain run exactly as they did, and `stamp == nullptr` (every
// tier below `measured`) skips the whole
// byproduct pass. `via == 0` means "unstamped", and an unstamped record
// serializes byte-identically to the pre-audit form. `keep` marks an admit that
// was PRICED but not CONTESTED (the binding held), so it carries a price and
// nothing else: no runner, no baselines, no divergence.
// `alt_hint`/`alt_rr` price
// the naive baselines' boxes with the SAME score that priced the winner — the
// only honest common unit (quote doctrine, llmp-spec §5.3).
struct TuneStamp {
  int via = 0;              // 0 unstamped · 1 hot bin · 2 belief · 3 prior
  BackendId runner = 0;     // second-best candidate (0 = no rival)
  std::string runner_name;  // resolved while L3 is held
  double ratio = 0.0;       // winner ÷ second score (0 = no rival)
  double price = 0.0;       // winner's score: predicted tok/s of the WHOLE TURN,
                            // reservation factor already multiplied in (§5.6)
  double alt_hint = 0.0;    // static-hint argmax's box, same scoring
  double alt_rr = 0.0;      // round-robin continuation's box, same scoring
  bool div_hint = false;    // hint argmax ≠ winner
  bool div_rr = false;      // rr pick ≠ winner
};

class Lease {                        // move-only RAII; ctor private (Router makes)
 public:
  Lease(Lease&&); Lease& operator=(Lease&&); ~Lease();
  BackendId backend() const; Backend& backend_ref() const;
  // M7.1 (decision #40): the decision this Lease was admitted by. Public read,
  // private write: the Lease is the only thing that crosses L3 holding the
  // fact, and the proxy only copies it — nothing downstream may edit it.
  const TuneStamp& tune_stamp() const;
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
  // fires inline at pass end on the causing thread (= the threaded law,
  // §4.4); the poll build injects a shim submitting to reactor.post().
  // Never blocks. Immediate Lease if admitted now; TicketId if queued (`done`
  // fires later — the only outcome channel for queued tickets; QueueTimeout
  // is ALWAYS a ticket outcome); immediate Reject ONLY for no-candidates-at-
  // enqueue cases (NoHealthyBackend/Shutdown, plus BoundFull when policy
  // Reject binds a full backend §7.2; done not called). Bound
  // (affinity) tickets: per-backend FIFO, policy Wait|Spill|Reject per §7.2;
  // unbound: single global FIFO, re-scored every pass. `timeout` is recorded
  // on the ticket — nothing fires it by itself (see expire_ticket).
  std::variant<Lease, TicketId, Reject> try_acquire(const RouteRequest&,
                                                    util::Duration timeout,
                                                    AdmitFn done);
  // Timeout seam: resolves done(Reject::QueueTimeout) + EvQueueTimeout emit +
  // EvQueue leave; no-op if the ticket is already resolved. Threaded build:
  // called by acquire()'s slice loop when the deadline passes; shared tests
  // drive it directly; poll build wires it to a reactor timer.
  void expire_ticket(TicketId);
  // Idempotent; resolves done(why) + EvQueue(depth-1); FIRST RESOLVER WINS,
  // later resolution attempts are no-ops (§2 pass rule). Called from the
  // CancelFn path (hangup/stop) and shutdown.
  void cancel_ticket(TicketId, Reject why);
  // Shutdown latch (both variants; app shutdown step ②): latches — new
  // try_acquire returns at-enqueue Reject::Shutdown and every queued ticket
  // is cancel_ticket(id, Shutdown). Idempotent.
  void begin_shutdown();
  // Blocking convenience — THREADED BUILD ONLY (separate TU `router_wait.cpp`;
  // the poll build compiles the kernel without it): try_acquire, and if
  // Ticket waits on a ticket-local condvar (L8, llmp-spec §4.4) in ≤ 250 ms
  // slices evaluating `cancel` (CancelFn: stop ∨ client-hangup probe; true →
  // cancel_ticket(id, Shutdown); hangup and stop share this outcome — proxy
  // distinguishes via the sink probe if it cares). Returns the same variant
  // the AdmitFn would have received.
  std::variant<Lease, Reject> acquire(const RouteRequest&, util::Duration timeout,
                                      const CancelFn& cancel);
  void release(BackendId, util::TimePoint now);       // Lease dtor calls this
  // Health state machine (llmp-spec §7.4): Unknown|Healthy|Unhealthy per backend,
  // Unknown (pre-first-probe) is never a candidate. ok=false transitions
  // immediately: evict bindings (AffinityIndex::evict_backend), clear warm_holder,
  // emit EvBackendState + EvSessionEvicted(reason=BackendDown), and — policy Spill —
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
};
```

## 2. Behavior Notes (normative; tests pin every bullet)

- Single `std::mutex mtx_` (L3). **The kernel never blocks**: `try_acquire`,
  `release`, `on_health`, `cancel_ticket`, `expire_ticket` mutate ticket state
  under L3 and return; the only waits are in the threaded `acquire()` wrapper
  (ticket-local condvar L8, ≤ 250 ms slices, `CancelFn` evaluated each slice;
  llmp-spec §4.4). **Admission-pass rule (kernel law, shared across
  variants):** every wake source (lease release / health change / ticket
  join/leave/expire/cancel) runs one pass under L3 that collects
  admissions/cancellations into a local list; `AdmitFn` callbacks fire **only
  after the pass completes and L3 is released** — never under L3 — on the
  thread that caused the transition. A callback may re-enter `Router`
  (a re-`try_acquire` gets a fresh, higher ticket — fairness preserved).
  Each ticket resolves **exactly once**: first resolver
  (`Lease`-admission / `cancel_ticket` / `expire_ticket`) wins; later
  resolution attempts are no-ops and `AdmitFn` never fires twice or after
  the Router's destruction. Pinned by `test_ticket_kernel_pass`.
  Calls allowed while holding L3: `StatusSink::emit` (L4) and the `EvictSink`
  push (L6) — declared orders only. Never touch I/O, logging, http types, or
  `AdmitFn` under L3. Policy `score()` is called under L3 (pure by contract).
- Kernel algorithm exactly as llmp-spec §7.1–§7.2 (expressed around tickets),
  including:
  - healthy filter; `active < slots` filter; **`exclude` filter (retry blacklist
    — never a candidate, both at decision time and on every queue wake)**;
  - warm penalty: `warm_holder.has_value() && warm_holder != session &&
    now - warm_since <= cache_reserve` → `score *= warm_penalty`;
  - `cache_reserve == 0` disables the penalty entirely;
  - tie-break chain: fewer active → least `last_used` → lexicographic name
    (deterministic in tests);
  - binding hit whose backend is unhealthy: `Wait` waits (no silent spill), logs;
  - `Spill` excludes the bound backend and falls into unbound scoring; **if
    unbound scoring yields no candidate, the waiter lands in the global FIFO**
    (not Reject);
  - **one monotonic ticket counter across the global FIFO and all bound FIFOs**;
    head-of-queue (no barging) checked per queue at admit;
  - **bound waiters own their backend's releases**: on release at X, X's bound
    head is admitted before unbound waiters may claim that slot (assert in
    tests); bound queues only consume X's capacity, so the global FIFO cannot
    starve;
  - on admit: `active++`, `last_used = now`, `warm_holder = session_id`,
    `warm_since = now`; **on release: `warm_holder = session`, `warm_since =
    now` (cache-complete refresh, llmp-spec §7.1)** — Lease dtor calls `release`
    exactly once and runs the admission pass; Router records each lease's
    acquisition time (per-backend oldest feeds `BackendStats::
    oldest_lease_age_s`, §5.3/C18);
  - **`Reject::QueueTimeout` is always a ticket outcome**: `expire_ticket(id)`
    resolves `done(Reject::QueueTimeout)` + `EvQueueTimeout` emit (never
    returned directly by `try_acquire`); indefinite tickets end only via
    `cancel_ticket` (stop/hangup) or `NoHealthyBackend` from the all-down
    grace (reject only after all backends have been unhealthy continuously
    ≥ one full health window, tracked via `last_ok`);
  - waiter starvation impossible: head-of-queue blocks later arrivals from
    jumping ahead (queue ticket numbers checked at admit).
- `AffinityIndex.resolve` per §6.2: walk `chain` deepest→shallowest; first
  checkpoint present in the map; among candidates prefer deepest own-chain;
  still-tied → nullopt. Header sessions resolve without the index (never
  consulted). `index()` on an existing session with a *shorter* digest (context
  loss) REPLACES checkpoints (session re-pinned, stale deeper entries dropped).
- `sweep`: TTL first (all expired), then LRU while `size() > max_bindings`;
  skips bindings with `refs > 0` (they sweep next tick). Emits `EvictNotice` per
  evicted binding; clears that backend's `warm_holder` if it matches
  (done via a callback the Router registers — core-internal wiring, no I/O).
- `evict_backend`: drops every binding on the backend immediately (refs
  included — the backend is unreachable, in-flight leases end on their own via
  upstream failure) with reason `BackendDown`; emits `EvSessionEvicted` per
  binding.
- Health state (llmp-spec §7.4) lives here (the poller in `llamacpp` only calls
  `on_health`): start state Unknown; Unknown/Unhealthy are never candidates;
  `on_health(id, true)` from Unknown → Healthy (first probe) with no binding
  effects; from Unhealthy → Healthy (rejoin, cold backend, `down_since` cleared).
  All-down rejection (§7.4) applies its grace window from the moment the LAST
  healthy backend fell.
- **Router event emissions** (via injected `StatusSink`, under L3 — §5.5 C9):
  `EvQueue{backend|"" , depth}` on every ticket join (`try_acquire` returning
  a `TicketId`) / leave (resolution by admit, cancel, or expire);
  `EvQueueTimeout` when `expire_ticket` resolves a ticket (before its
  `AdmitFn` fires with `Reject::QueueTimeout`); `EvAlert{all_backends_down}`
  once on entering all-down; there is **no** recovery alert code — clearing
  is implicit via `EvBackendState` (console shows transitions only);
  `exclude`d backends are skipped as candidates without emitting events.
- **The audit rides the same seam, never a new one (M7.1, decision #40).**
  `best_locked(req, forbid, TuneStamp*)` runs its selection loop UNTOUCHED and
  derives the stamp beside it: the runner-up is tracked by the same comparisons
  the winner is, the hint argmax and the round-robin pick come from the SAME
  candidate filter (same `forbid`, same health/slot/exclude gates), and both are
  then priced by the same `policy_.score()` that priced the winner. Nothing in
  the loop reads the stamp; `price_source` is the only policy read added, and it
  is pure. The Router's round-robin cursor for the baseline advances ONLY on a
  stamped decision, so it is a witness to the rotation and never a participant
  in placement. A re-decide (a queued ticket resolving) IS a decision and stamps
  too; a bound-keep admit that never consulted scoring stamps ONE score of the
  box it kept, with `keep` set and no rival or baseline (it contested nothing, and
  a fleet whose prefix-bound traffic wrote nothing would audit a minority of
  itself), and the veto
  path stamps the box it moved TO with the ratio it compared.
- **A migration is a fact, so it goes on the bus** (decision #40): when
  `migration_target` returns a different box and that box re-validates, the
  Router emits `EvTuneMigrate{session, from, to, ratio}` (under L3, like every
  other Router event) with the ratio re-derived from the same pure scores at the
  same instant — not a remembered number that could drift from the one that
  fired the veto. The app wires the Router's sink as
  `FanoutSink{StatusModel, PerfTap}` at any tuned tier, which is what makes the
  stream's record and `/stats.perf.tuning.migrations` one fact counted once.
- Determinism: with a fake clock and the same call sequence, decisions must be
  bit-identical across runs (no unordered_map iteration influencing choices — use
  map/flat containers where order matters).

## 3. Acceptance Tests (BEFORE implementation)

`tests/core/` with a shared `fake_clock` helper (advances only when told) and a
`test harness` that builds a 3-backend registry (jaguar/taddy-1/taddy-2 per
llmp-spec §7.1 example). The suite is split in two:

**SHARED TICKET-KERNEL SUITE — declared normative for BOTH llmp variants
(threaded + future poll): the shared ticket-kernel suite runs unchanged in
both variants (fake clock), driving `try_acquire`/`cancel_ticket`/
`expire_ticket` directly (00-infra shared-seam manifest).** No real threads,
no wall clock — this is what "QueueTimeout at exact fake time" always meant,
now literally implementable.

- `test_ticket_kernel_lifecycle` — `AdmitFn` fires EXACTLY ONCE per ticket across
  admit/cancel/expire interleavings; `cancel_ticket` is idempotent and the
  **first resolver wins** (expire-after-admit and cancel-after-resolve are
  no-ops); at-enqueue `Reject` (`NoHealthyBackend`/`Shutdown`/`BoundFull`
  policy-reject) never calls `done` — `BoundFull` maps to 429 with
  `Retry-After: 1` (`translate_reject`).
- `test_ticket_kernel_pass` — pins both pass properties (§2 admission-pass
  rule, llmp-spec §4.4): (a) all
  `AdmitFn`s of one pass fire **after the pass completes** (callback sees the
  fully-applied post-pass state; threaded build additionally asserts L3 is
  not held at callback entry via `DEBUG_LOCK_ORDER`); (b) `cancel_ticket`
  invoked from inside a callback, racing the pass, resolves exactly once.
- `test_router_queue` — the former blocked-call scenarios, now ticket-driven
  with identical assertions: bound-wait admitted exactly on release (FIFO
  order across 2 waiters, recorded via `AdmitFn`); global FIFO for unbound
  with re-scoring (first release goes to head-of-queue even if a later waiter
  would score a better backend); **QueueTimeout at exact fake time** via
  `expire_ticket`; indefinite + `cancel_ticket` → `Shutdown`; head-of-queue
  ticket blocks barging; **bound-owns-its-releases: with an unbound
  head-of-queue waiter and a bound waiter both waiting on X's only slot, the
  bound waiter gets the release**; **spill-with-no-candidate lands in global
  FIFO and is admitted on the next any-backend release**; **warm refresh on
  release: after S releases X, warm_since(X)==release time and a different
  session's score at now < warm_since+reserve is penalized**; **exclude list:
  excluded backend never chosen even when it is the only candidate; wake with
  exclude re-decides to second-best**.
- `test_router_motivating`: **the full 8-step jaguar/taddy scenario** on a
  fake clock with manual lease hold/release (every `try_acquire` returns an
  immediate `Lease` — the trace never queues); asserts backend assignment at
  each step and warm-holder transitions.
- `test_router_motivating_cancel_hangup`: queued ticket cancelled via
  `cancel_ticket` (the kernel-side drive of the hangup path) is removed and
  the following waiter advances (no ticket hold). The `CancelFn →
  cancel_ticket` composition itself is wrapper-suite territory (below).
- `test_router_failover`: unhealthy exclusion; bound ticket on unhealthy
  backend times out via `expire_ticket` (not spilled); reject-after-all-
  unhealthy grace window delivered as `done(NoHealthyBackend)`; rejoin on
  on_health(ok).
- `test_health_states`: Unknown never a candidate (try_acquire →
  NoHealthyBackend until first on_health(true)); Healthy→Unhealthy immediate
  on on_health(false) incl. binding eviction (reason BackendDown),
  warm_holder cleared, EvSessionEvicted + EvBackendState emitted; Spill
  policy re-decides bound waiters on the down event; recovery re-admits as
  cold (no warm penalty); down_since present in snapshot;
  `oldest_lease_age_s`/`queued_oldest_age` advance on the fake clock with a
  held lease / parked head-of-queue ticket (llmp-spec §5.3 gauges).
- `test_lease`: move semantics, exactly-once release (double-release impossible
  by construction — moved-from Lease is inert), release drives the admission
  pass (a waiting ticket's `AdmitFn` fires with the freed slot).
- `test_digest`, `test_affinity`, `test_policy`: unchanged pure-logic tests —
  checkpoint chain depths; block-boundary alignment; sampling-param changes
  don't change digest (delegates json module — integration check);
  session_id stability; bind→resolve; deepest-hit wins (two sessions sharing
  3 checkpoints diverge at 4th); ambiguity tie → nullopt; TTL expiry; LRU cap
  eviction order; `index()` shorter-digest replacement; refs block eviction;
  scoring table-driven — every case of §7.1 (warm penalty on/off,
  cache_reserve=0, active degradation, unhealthy filter, slot-full filter,
  all tie-break rules).
- `test_tuned_policy` (M6c, fake `MeasuredSpeedSource`): cold/declining/
  nonpositive source ⇒ score identical to `StaticWeightPolicy` (exact
  v0.1.1); hot value replaces only the prior — active degradation and warm
  penalty multiply the MEASURED number; filters return −1.0 without ever
  consulting the oracle (score runs under L3 — no cost on filtered rows).
- `test_load_policy` (M6d, fake `PlacementOracle`): all-cold score is
  BIT-IDENTICAL to `StaticWeightPolicy` (matrix: speeds, active, warm
  penalty on/off, k=11 beyond the bins — cold prior unclamped — every
  filter, null and empty oracle); hot tps@k replaces the prior for exactly
  that k; prefill charges (canonical−hit_bytes)/4 ÷ prefill_tps ONLY to the
  affinity backend (others honestly full); queue term
  queued_hint·(tokens_est/tps)/slots; filters short-circuit before any
  oracle read. `test_digest`: `hit_bytes_for` depth translation (0/partial/
  full/clamped, §6.2 chain geometry). #41 freeze: this file's `FakeOracle`
  answers `prefill_floor` FALSE on purpose — the pre-#41 surface — and
  `freeze_the_floor_hook_defaults_to_zero` reproduces the pinned prefill double
  and the full-hit pure-rate value from it; it exists to fail LOUDLY the day
  the floor term becomes unconditional in `LoadPolicy::score` or a measured-
  tier override leaks into load's virtual table.
- `test_cache_policy` (M6e): cold model ⇒ bit-identical to LoadPolicy (the
  penalty survives unpriced); partial pricing (tps-only, prefill-only, no
  digest) keeps it; chain-hit-on-candidate and bound-overflow escape EXACTLY
  the 0.25 (×4 exactness asserted); per-candidate gating in one pass (a
  measured box escapes while its unmeasured neighbour keeps its penalty).
  #41 freeze: `freeze_cache_tier_covers_answer_is_unchanged` pins that the
  escape, the ×4 property and the unpriced neighbour are byte-identical with
  the floor UNKNOWN and with it ANSWERED — decision #41 tightened
  `arithmetic_covers` by a `MeasuredPolicy` override, not here, so tune=cache
  placement cannot know the floor exists.
- `test_audit_stamp` (M7.1, fake oracle + fake clock, decision #40): a measured
  admit stamps `via`/`price`/`runner`/`ratio` and prices BOTH naive baselines
  with the winner's own score, flagging each one whose box differed; the same
  policy class at `--tune=cache` over the same traffic decides IDENTICALLY and
  leaves every stamp field zero (the freeze pinned at the kernel, not just in
  the renderer); all-cold stamps `prior` with both baselines agreeing (no
  invented divergence); the audit's round-robin cursor moves with the admits
  while placement never does; a binding affinity KEEPS stamps nothing, the
  veto's move stamps the target and emits `EvTuneMigrate` whose ratio is the
  same number the lease carries; a queued ticket's re-decide stamps, and a lone
  candidate has no runner-up and no ratio (never a fabricated 1.0).
- `test_measured_policy` (M7, fake oracle): all-cold (rate_estimate false) ⇒
  bit-identical to CachePolicy/static incl. ties (the doctrine, unamended); a
  trusted posterior fills ONLY cold bins (a hot bin at k wins verbatim over it);
  the multiplier is exactly exp(0.5·σ_log) and lands ONLY on posterior-sourced
  candidates (hot-bin candidates carry none); the anti-exile flip (an exiled
  box's regrown σ eventually outscores the incumbent); filters still
  short-circuit before every oracle read. `price_source` (M7.1, decision #40)
  answers hot/belief/prior for exactly the branch `tps_for` took at that k, 0
  for every tier below `measured`, and leaves a score byte-identical when
  asked (purity: the audit is never a placement input). #41 (decision #41):
  `t_pre = uncached/pt + floor` at THIS tier only — an unknown floor is
  bit-identical to pre-#41 (and the full-hit pure-rate shortcut comes back),
  a FULL HIT charges the box's floor instead of ≈0, the §7.1 penalty is priced
  away only when the floor is known — hit door and spill door, one gate two
  doors — and an oracle that ANSWERS `prefill_floor` still leaves load|cache
  on their old doubles; the warm-vs-move flip is pinned IN FLOOR UNITS in both
  phases (`warm_rival_must_beat_the_incumbent_by_more_than_a_floor`): with
  BOTH candidates' floors known and equal the floor CANCELS in the `T`
  comparison — the rival wins by clearing the move's re-prefill cost by LESS
  than one floor — while an UNKNOWN incumbent floor is a defense of exactly
  one floor: the rival must beat the move cost by MORE than it, and must not
  win by less (both directions asserted; the phases' boundary is one floor).
- `test_measured_migration` (M7, real Router, fake clock): bound direct-admit
  keeps its backend when the margin is under threshold, under dwell, or inside
  cooldown; a sustained margin ≥ threshold moves the admit AND re-binds
  (binding follows service); margin ≤ 1.0 disables the seam; every non-measured
  policy keeps the binding verbatim (default `migration_target`).

**THREADED-ONLY WRAPPER SUITE** (blocking-wrapper and transport tests are
threaded-only; not compiled in the poll build):

- `test_acquire_wrapper` — `acquire` + `CancelFn` semantics: immediate-`Lease`
  pass-through; deadline expiry surfaces as `QueueTimeout` (short **wall
  clock** timeouts + `test::latency` slack — "exact time" assertions belong
  to the shared fake-clock suite, never here); `CancelFn` flipping true
  makes the wrapper call `cancel_ticket(id, Shutdown)` and return that
  outcome; a release landing between slices is observed (ticket-local wake
  has no lost wakeup); the resolved outcome equals what the ticket's
  `AdmitFn` would have received.
- `test_threading_smoke` (label `slow`): 8 threads × 100 acquire/release on 2
  backends, fake work, assert active never exceeds slots, no deadlock within
  watchdog 10 s, final state clean, every wrapper resolution exactly-once
  under contention. (Real std::thread is allowed ONLY in this file.)

## 4. Agent Brief

You own `src/core/` and `tests/core/`. You may develop entirely in parallel with
`http` (no dependency). Do NOT introduce I/O or threads in the kernel (except the
one smoke test; the `acquire()` wait lives in `router_wait.cpp`, its own TU, so
the shared kernel sources stay byte-shareable with the future poll variant —
00-infra shared seams). Every behavior bullet above needs a test; when behavior is
ambiguous, pick the interpretation that matches llmp-spec §7 prose and note it in
the test name.

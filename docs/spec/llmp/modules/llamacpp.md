# Module — llamacpp

Depends on: `util`, `http`, `core`. Encapsulates everything llama.cpp-specific:
health polling, model-list refresh, `/slots` monitoring, optional slot erase on
eviction. Everything speaks plain HTTP via `http::Client` — no compile-time
knowledge of llama beyond its documented REST surface.

## 1. Verified llama.cpp Facts This Module Relies On

(master branch, reviewed Oct 2026 — all confirmed against `tools/server/README.md`)

- `GET /health` → 200 `{"status":"ok"}` once loaded; 503 `{"error":{...
  "Loading model"...}}` while loading. `/health` needs no API key.
- `GET /slots` (enabled by default since 2025; `--slots` can disable) → JSON array
  of slots: `{id, state: idle|processing|processing-continuing|paused,
  n_ctx, n_prompt, n_cache, n_predict, cache_prompt, ...}`; some slots include
  `prompt_id`/`speculative`. With `-np 1` exactly one slot. **Two vocabularies
  answer this in the wild.** The modern one above; and an older one — captured
  live from a fleet whose `/slots` is answered behind a wrapper — of
  `{id, n_ctx, is_processing, n_prompt_tokens}`, carrying neither a state string
  nor any cache counter. `id` is an ARRAY of the grouped slot ids where the
  server groups slots (`-np N`), not a number. llmp reads both (§3);
  mockllama answers the older one with `--slots-shape alt` so it stays testable.
  **The two vocabularies do not describe the same phase of a request.** Measured
  live on a Strata fleet: a fresh 90k-token prompt held `is_processing: true` on
  its slot for the WHOLE 16 s prefill (106 samples at 10 Hz), and a 500-token
  decode on a fresh prompt left it `false` for every sample of its 6.4 s. So
  `is_processing` answers "is this slot PROMPT-PROCESSING", NOT "is this slot
  busy" — a decoding slot answers `false`, and translating that flag to
  processing|idle invents an idle for every slot that is mid-generation. The
  modern `state` field does stay `"processing"` through decoding, which is why
  the two names cannot share one word: llmp marks rows read off the narrow
  vocabulary with `prefill_only` (§3, §5.3) so the panel prints `prefill` where
  it means prefill and refuses to read an all-idle strip as an idle backend
  while it holds leases there (src/ui/app.js) — only the backend knows its
  slots, only llmp knows its requests, and neither gets to over-report the
  other. `--slots-shape strata` replays the narrow flag with a `--prefill-ms`
  window so tests can place the phase inside a poll interval instead of racing
  it. (`n_prompt_tokens` on the same fleet counts HELD prompt tokens, not
  liveness: it dropped by exactly the 90 081 tokens of a finishing request.)
- `POST /slots/{id}?action=erase` clears that slot's cache; `action=save|restore`
  require `--slot-save-path` (we never use them). `--slots` disabled → 501.
- `GET /v1/models` → `{"object":"list","data":[{"id":...,"object":"model",...}]}`.
- `GET /props` is **NOT a llama.cpp-standard shape**. Stock llama.cpp answers it
  with a small flat document (`build_info`, `model_path_aliases`, `n_ctx`, …) and
  older builds 404 the route; the live fleet (measured 2026-12-08) answers it
  from a rewritten wrapper with `{build_info: "Strata 0.1.69", model_alias,
  model_path, total_slots, chat_template, chat_template_caps,
  default_generation_settings: {n_ctx, ...}, modalities: {vision}, is_sleeping,
  models_autoload}` — ~11 KB of which **94% is `chat_template`**. Two facts
  follow for the reader (§3): it is TOLERANT (every field optional and untyped
  until checked — an absent field stays unreported, a wrong-typed one reads the
  same), and `chat_template` is dropped AT THE PARSE BOUNDARY (a document of
  prompt grammar is not something llmp copies into its caches or documents).
  `total_slots` — the slots the PROCESS started with — is the fact the read
  exists for: no other endpoint says what `-np` actually was.
- `GET /metrics` is **neither a llama.cpp-standard route nor a standard shape**.
  Stock llama.cpp without `--metrics` 404s it; stock llama.cpp WITH `--metrics`
  answers **Prometheus text** (`text/plain`, `#`-first body); the live fleet
  (measured 2026-12-08) answers a vendor JSON document of ~15 KB —
  `{engine, live, requests, conversation_cache, requests_kept, totals, hardware,
  hardware_static, history, time}`. Three consequences for the reader (§3): the
  two "will never answer JSON here" witnesses both latch `Unsupported`; the
  ~13 KB of `requests[]`/`history`/`hardware` is dropped at the parse boundary
  (73% of the body churns per poll, so nothing above the parse keeps it); and
  `live.slots[].state` is NOT read — measured to say `idle` on a box that was
  mid-decode, the same blind word `/slots` gives, so a per-slot picture drawn
  from it would launder a known-lie. What is kept is what no llama.cpp endpoint
  says: `live.state` at BACKEND granularity, the backend's own queue depths, and
  `totals.reused / prompt_tokens`, the box's own KV reuse.
- Prompt caching on by default (`--cache-prompt`); slot selection by LCP prefix
  similarity with `-sps` threshold; `--cache-ram` (8 GiB default) +
  `--cache-idle-slots` move idle KV to a RAM cache with LRU. **llmp must never
  assume it can pin a request to a specific slot** — routing at backend
  granularity is the contract; llama.cpp's internal matching handles the rest.
- No client identity: HTTP is stateless there; keep-alive connections are not
  "sessions"; more distinct cached prompts than slots causes re-prefill cost,
  never an error. This is why the motivating-example step-8 "cleanup" reduces to
  llmp-side binding expiry (llmp-spec decision log #8).
- Open bugs (#27148, #30961): RAM prompt cache can restore *wrong* conversation
  content under concurrency — motivates `--erase-on-evict` existing at all.
- SSE keepalive: llama.cpp sends `: ping` comment events every
  `--sse-ping-interval` (default 30 s), which is why llmp's streaming read uses no
  timeout (§8 of master spec).

## 2. Public API (frozen signatures)

### `<llmp/llamacpp/adapter.hpp>`
```cpp
namespace llmp::llamacpp {

struct SlotInfo { int64_t id; std::string state;
                  int64_t n_ctx=0, n_prompt=0, n_cache=0, n_predict=0;
                  bool cache_prompt=false; std::string prompt_id; };

class Adapter {                    // per-backend
 public:
  Adapter(BackendId, http::Client&, status::StatusSink* = nullptr,
          util::LogLevel = util::LogLevel::Info);
  // health + models (called by the health-poller thread): ALL control-plane
  // calls in this module (health probe, model refresh, /slots read, erase)
  // go through http::Client::probe / probe_post — a DEDICATED (non-pooled)
  // connection with the ENTIRE transaction (connect + head + body) bounded
  // by
  // Config::probe_timeout (← --probe-timeout, default 5 s). They NEVER ride
  // the keep-alive pool and NEVER inherit the 600 s non-stream REQUEST read
  // timeout (that budget belongs to the proxy request path only; §8).
  bool probe_health(util::TimePoint now, std::string& err);   // GET /health
  std::optional<std::vector<std::string>> refresh_models(std::string& err);
  // slots (observability + optional cleanup):
  std::optional<std::vector<SlotInfo>> get_slots(std::string& err);   // 501 → nullopt, not an error state
  // optional eviction cleanup (--erase-on-evict, default OFF):
  // Erases slots that are (a) state=="idle" AND (b) show cached content —
  // defined as (n_cache > 0 || n_prompt > 0); if BOTH fields are absent from
  // the payload (schema drift), erase every idle slot (safe: a brand-new
  // session never expects cached content, worst case is lost re-prefill).
  // NEVER a processing/paused slot. On -np 1 the single idle slot is the
  // evicted one by construction. `now` is injected (fake-clock testable
  // debounce). Failures are reported via EvAlert{erase_failed} (never
  // propagated to routing state).
  int erase_idle_slots(std::string& err, util::TimePoint now);
  // gauges (pulled by StatusModel, llmp-spec §5.5 C18):
  uint64_t erase_count() const;    // successful erase actions
  util::TimePoint last_erase() const;
};

class HealthPoller {               // drives probes for all backends on a ticker
 public:
  HealthPoller(std::vector<Adapter*>&, core::Router&, ModelRegistry&,
               const util::Options&);
  void tick(util::TimePoint now);  // called by the maintenance ticker thread;
                                   // own class holds no thread (testability)
                                   // — feeds Router::on_health (C14) and
                                   // ModelRegistry::update (C15)
  // Dual cadence (llmp-spec §7.4): Healthy backends probed every
  // --health-interval (default 15 s); Unhealthy backends every
  // --offline-probe-interval (default 60 s); all backends probed once
  // immediately at startup (Unknown → Healthy/Unhealthy); --health-interval 0
  // disables all probing (backends start Healthy).
  // Probe isolation (normative): probes run SERIALLY on the poller thread,
  // each on its own dedicated connection fully bounded by --probe-timeout —
  // worst case, one wedged (TCP-accepting, non-responding) backend delays
  // the NEXT backend's probe by ≤ probe-timeout, never by the 600 s request
  // read timeout. If a full poller iteration (all due probes) exceeds
  // --health-interval, emit EvAlert{probe_iteration_overrun} ONCE per
  // down→overrun transition (console WARN; cleared when an iteration fits).
};

// Model registry for /v1/models aggregation (union of backends' model ids with
// their aliases; first-seen backend wins for duplicate ids):
class ModelRegistry {
 public:
  void update(BackendId, std::vector<std::string> model_ids);
  json::Value oai_models_document() const;
};
}}
```

### `<llmp/llamacpp/slots.hpp>` (v0.3 — KV panel cache)

```cpp
class SlotsCache {                    // shared between the poller (writer) and
  struct Slot { int64_t id; std::string state;   // the /stats gauge pull
                int64_t n_ctx, n_prompt, n_cache, n_predict; bool cache_prompt; };
  enum class State { Ok, Off, Unsupported, Unavailable, Pending };
  struct Entry { State state; util::TimePoint at; std::string note;
                 std::vector<Slot> rows; };
  void put(const std::string& backend, Entry e);
  Entry get(const std::string& backend) const;   // unknown ⇒ State::Pending
};
// HealthPoller gains: void set_slots_cache(SlotsCache*);  // unwired ⇒ no /slots
```

Keyed by backend NAME (the name is what `/stats` renders and what the gauge pull
has in hand). `Adapter::read_slots(rows, err)` is the tri-state public read
(`SlotsRead::Ok|Unsupported|Failed`) that `get_slots()`'s optional cannot
express: a panel that has to explain an empty KV view must tell "this build has
no slot endpoint" from "the read failed".

`HealthPoller` gains `set_slots_cache()` (§3); `SlotsCache` lives in the app,
which owns both threads.

### `<llmp/llamacpp/props.hpp>` (v0.4 — backend identity cache)

```cpp
struct Props { std::string build_info, model_alias;   // whatever /props said;
               int64_t total_slots = -1, n_ctx = -1;  // -1 = "not said",
               bool vision = false, sleeping = false; };  // never 0-invented
class PropsCache {                    // shared between the poller (writer) and
  enum class State { Ok, Unsupported, // the /stats gauge pull. NO "off": the
                     Unavailable, Pending };   // read has no flag to be off
  struct Entry { State state; util::TimePoint at; std::string note;
                 Props props; };
  void put(const std::string& backend, Entry e);
  Entry get(const std::string& backend) const;   // unknown ⇒ State::Pending
};
// HealthPoller gains: void set_props_cache(PropsCache*);  // unwired ⇒ no /props
// Adapter gains: PropsRead read_props(Props& out, std::string& err);
//   (PropsRead::Ok|Unsupported|Failed; 404 AND 501 latch Unsupported on the
//    adapter — stock llama.cpp 404s the route, so the /slots 501-alone rule
//    does not transfer)
```

Keyed by backend NAME like `SlotsCache`, same leaf-mutex copy-in/copy-out.
The State vocabulary is `SlotsCache`'s minus `off` on purpose: props are
fetched unconditionally (one ~600 B read per backend per healthy epoch is
cheaper than a flag, an explanation of the flag, and a panel that says
"polling off"), and `pending` alone covers "no read yet" and "down, deferred
until the next healthy epoch".

### `<llmp/llamacpp/metrics.hpp>` (v0.4 — backend scoreboard cache)

```cpp
struct BeMetrics {                      // the ~1.8 KB kept of a measured ~15 KB
  std::string live_state;               // body: "-1"/"" = "the backend did not
  int64_t live_queued = -1, live_running = -1, live_waiting = -1,  // say", never
          live_admitting = -1, live_outside_slots = -1;            // 0-invented
  double live_tok_s = -1.0;
  int64_t requests = -1, prompt_tokens = -1, reused = -1, output_tokens = -1;
  double prompt_ms = -1.0, decode_ms = -1.0;
  int64_t conv_requests_reused = -1, conv_reused_tokens = -1, conv_parks = -1,
          conv_restores = -1, conv_evictions = -1, conv_bytes = -1,
          conv_budget_mib = -1;
  bool present() const;
};
class MetricsCache {                    // the SLOTS ladder, `Off` included:
  enum class State { Ok, Off,           // this read has a flag, so "off" is a
                     Unsupported,       // renderable answer a default build
                     Unavailable, Pending };   // always gives
  struct Entry { State state; util::TimePoint at; std::string note;
                 BeMetrics metrics; };  // a Failed poll keeps the last good
  void put(const std::string& backend, Entry e);
  Entry get(const std::string& backend) const;   // unknown ⇒ State::Pending
};
// HealthPoller gains: void set_metrics_cache(MetricsCache*);  // unwired ⇒ no
//   /metrics traffic, whatever the flag says
// Adapter gains: MetricsRead read_metrics(BeMetrics& out, std::string& err);
//   (MetricsRead::Ok|Unsupported|Failed; 404/501 latch AND a 200 that is
//    Prometheus text latches — declared text/* or a '#' first char; garbage
//    under a JSON content-type is Failed, never latched)
```

Keyed by backend NAME, same leaf-mutex copy-in/copy-out as the two caches above.
The flat shape (three logical groups in one struct, names kept in the backend's
own words — `reused`, `parks`) is deliberate: the `/stats` render prefixes them
`live_*`/`conv_*` so a reader never mistakes `reused` for llmp's `cache_hit`, and
nothing between the parse and the document wants a nested type it would have to
invent sentinels for.

## 3. Behavior Notes

- `probe_health` result feeds `Router::on_health` only — no other routing input.
- **Probe budget:** every control-plane transaction (health probe, model
  refresh — the ModelRegistry refresh budget is the same `--probe-timeout`
  per backend — plus `/slots` reads and erases from the ticker) is bounded
  end-to-end by `--probe-timeout` on a dedicated connection; a timeout is a
  probe failure (backend → Unhealthy via `on_health(false)` for health
  probes), not a transport bug. Probes are governed by `--probe-timeout`,
  **not** by the 600 s non-stream REQUEST read timeout of the proxy path.
- Flapping: any 200 → healthy immediately; failure → unhealthy immediately;
  consecutive-failure counter exposed in `last_error` string ("3 consecutive").
- `refresh_models` on startup and every `health_interval * 4`; failures keep the
  previous document. `ModelRegistry` output is static-shaped per OpenAI spec
  (`created` = llmp start epoch, `owned_by` = "llmp").
- `erase_idle_slots` is invoked from the maintenance ticker via a queue of
  `EvictNotice`s from `AffinityIndex::sweep` when `--erase-on-evict`; notices
  with reason `BackendDown` are **skipped** (unreachable — no point). Debounced
  per backend (at most once per `tick_interval`). If `/slots` returns 501, emit
  `EvAlert{slots_unsupported}` once per backend and stop attempting (feature
  unavailable).
- The adapter must tolerate llama.cpp's `/slots` schema drift: unknown fields
  ignored; missing fields default per struct above; **`n_cache` or `n_prompt`
  absent → treat as -1 (unknown)** — a reported `0` and an unreported count are
  different news, and only the latter earns a `?` on the panel. Idle slots with
  unknown cache still erase (idle+unknown-cache ⇒ erase is safe: the request
  pipeline never expects cached content for a new session).
- Mapping across the two vocabularies (§1), precise field first so a backend that
  answers both is never read through the coarse one: `state` when present, else
  derived from `is_processing` (`true` → `processing`, else `idle`); `n_prompt`
  when present, else `n_prompt_tokens`. `id` from an array takes its first
  element — reading an array as a number answers 0 for every slot.
- **KV panel polling (`--ui-slots`, v0.3).** `HealthPoller::set_slots_cache()`
  opts a poller into a `--ui-slots-interval` read of `GET /slots` per backend
  into a `SlotsCache` (header `<llmp/llamacpp/slots.hpp>`). Unwired callers —
  every pre-v0.3 test, `--no-ui` — see no `/slots` traffic at all. Rules that
  exist because the value is POLLED rather than observed:
  - Healthy backends only. A down backend's `/slots` can only fail, costing the
    serial probe budget for a row the panel would then have to explain away; the
    last good read stays cached and simply ages.
  - Runs LAST in `tick()` and OUTSIDE the `probe_iteration_overrun` window. That
    latch answers "is a health probe wedged?"; measuring a faster, separate
    poll inside it would fire the alert on KV traffic alone.
  - `501` latches per backend (`Adapter::read_slots`): no slot endpoint is a
    fact about the build, so it is asked once, ever, and the panel says
    "unsupported" instead of re-polling. The latch is the SAME flag the
    erase-on-evict path has always used — a backend without `/slots` fails both —
    and v0.3 gave it a second writer: the erase path runs on the maintenance
    ticker (T3), the KV poll on the health poller (T4), so the flag is
    `std::atomic<bool>` with relaxed ordering (one bit, one legal transition, and
    a missed sighting costs at most one probe). Any build with both
    `--erase-on-evict` and `--ui-slots` would otherwise race it.
  - A failed read keeps the previous rows and stamps the state `unavailable`
    plus the error in `note`: a panel that blanks on one timeout reads like the
    cache was flushed.
  - The cache is wired into the poller **regardless of `--ui`**, which is a
    decision rather than an oversight: `--ui-slots` feeds `/stats`, and `/stats`
    outlives `--no-ui` ("removes the pretty picture and the push channel, never
    the data"). Overloading `--no-ui` to also stop the polling would hide a
    polling decision inside a serving flag; `--no-ui-slots` is the one knob with
    that job. Pinned by `test_dashboard_lane
    ::no_ui_keeps_the_kv_data_and_drops_only_the_page`.
  - The cache mutex is a LEAF (copy in, copy out, nothing called under it) and
    the poller is its only writer, so the `/stats` reader (C18 gauge pull) can
    never block behind a wedged backend — worst case it reports a stale row.
    `slots_state`/`slots_age_s`/`slots_note` are how that staleness is stated
    instead of implied (llmp-spec §5.3).
- **Backend identity (`/props`, v0.4 — no flag).** `HealthPoller::set_props_cache()`
  opts a poller into ONE `GET /props` per backend per healthy epoch — fetched at
  first health and re-armed by every down→up transition — into a `PropsCache`
  (header `<llmp/llamacpp/props.hpp>`). Unwired callers see no `/props` traffic.
  The rules, and why each differs from the `/slots` poll above:
  - **Once per epoch, not on an interval.** Props are static in anything llmp
    reads: a restart can change every field, uptime changes none. A steady poll
    (say 15 s) would re-pay the fleet's ~11 KB answer ~1 MB/day per backend for
    identity facts nobody needs twice; the down→up re-arm keeps the restart case
    — the only writer of these facts — exact.
  - **Deferred, not consumed, while down** (a down `/props` can only fail, and
    the epoch starts when the backend is Healthy), but **consumed even when the
    fetch fails**: a backend answering 500 to a GET is a fact for this epoch,
    and re-reading every tick would hammer a wedged endpoint. The retry waits
    for the next down→up.
  - **404 AND 501 latch Unsupported** (`Adapter::read_props`, one fetch ever,
    the `slots_unsupported_` discipline): unlike `/slots` — where the route
    exists and 501 says "flag off" — a stock llama.cpp 404s `/props` outright,
    and reading only 501 would keep probing a server that has already told us
    the answer. 500/timeouts never latch: that is a fact about right now.
  - **A failed fetch keeps the last good read with its real age** (SlotsCache's
    rule): "which build is this" is worth answering from a dated memory.
  - **A `total_slots` that disagrees with the config's `slots=N` is carried and
    printed, not alerted** (v0.4.1 dropped `EvAlert{slot_count_mismatch}`): every
    busy-bar denominator on the dashboard follows the config number, so the
    identity line shows both when a process was started with a different `-np`.
    Alerting on it was a false alarm more often than not — capping admission
    below the slots a box has is a normal way to keep warm cache on compute that
    stops scaling — and the reading is on the card either way. Routing is
    untouched: a panel fact is not a health fact.
- **Backend scoreboard (`/metrics`, v0.4 — `--ui-backend-metrics`, DEFAULT
  OFF).** `HealthPoller::set_metrics_cache()` gives a poller somewhere to put the
  answer; `--ui-backend-metrics` is what makes it ask, at
  `--ui-backend-metrics-interval` (default 10 s, floor 5 s). Unwired OR
  flag-off ⇒ not one byte of `/metrics` traffic, which is the point: the measured
  bill is one fresh stdlib connection and ~15 ungzipped KB per backend per poll
  (~478 MB/day of loopback bytes across the four-box fleet at 10 s), and the
  answer — backend-granularity liveness, the backend's own queue, its KV-reuse
  ratio — is worth it to the operator who asks, not to every one.
  - **Interval-paced, not once-per-epoch** — the `/slots` model, not the `/props`
    one. These are instantaneous values, so freshness IS the value and the
    interval is what the bytes pay for. `validate()` refuses a sub-5 s cadence:
    "never at the 1–2 s tier" is a decision, and `validate()` is where decisions
    bind.
  - **Deferred while down** (a dead server's scoreboard can only fail and costs
    the serial probe budget for a row the panel explains anyway), resuming the
    interval after the backend is Healthy again. Unlike the `/props` epoch, a
    failed read does not consume anything permanent — the next tick simply re-asks.
  - **Three `Unsupported` witnesses, one latch**: `404`/`501` (no route — the
    stock llama.cpp default), and a `200` whose body is Prometheus text (a stock
    llama.cpp built `--metrics`), caught by the declared `text/*` or by the `#`
    that is the format's own first character. One fetch ever, because each
    unlatched retry is a fresh connection against a server that will never answer
    differently. `500`/timeouts/plain-garbage-under-a-JSON-type are `Failed` and
    never latch: those describe the last response, not the build.
  - **A `Failed` read keeps the last good scoreboard with its real age**
    (SlotsCache's rule): a panel that blanks on one timeout reads like the
    backend restarted, which is different and much louder news.
  - **The parse is a triage, not a copy**: `requests[]` and `history` (73% of the
    body, churned every poll), `hardware`/`hardware_static` (another panel's
    question) and `live.slots[]` (the blind `idle` word — llmp reads the backend's
    state, never invents a slot's) are dropped at the boundary and appear in no
    cache, document or log. `Adapter::metrics_unsupported_` is the latch, an
    atomic for the same reason the slot and props latches are (spec §3).
  - Runs in BOTH `tick()` paths (trust mode `--health-interval 0` included —
    trusted-healthy backends still have an identity worth showing) and outside
    the `probe_iteration_overrun` latch, like the KV pass for the same reason.
  - `chat_template` (~94% of the fleet's body) is never copied out of the
    parse, so a reader of `/stats` cannot tell whether the backend sent 600 B
    or 11 KB — only the ~600 B of facts exists past the adapter boundary.
- **The idle rate probe discovers its route (v0.5.2).** `Adapter::probe_decode`
  is the only place llmp WRITES a request instead of relaying one, so it has to
  know a route — and llmp knows no such thing anywhere else: a proxied request's
  path is the client's, relayed verbatim (spec §8's prefix-join is identity in
  v1), and the backend's self-descriptions (`/health`, `/props`, `/metrics`)
  name no routes at all (checked against the live fleet's documents). llama.cpp
  is not one route table either: stock answers the legacy `/completion`;
  the live wrapper (measured 2026-12-12) answers `/completion`,
  `/v1/completions`, `/tokenize` and `/apply-template` with
  `{"error":{"message":"not found"}}` and generates only on
  `/v1/chat/completions`. v0.5.1 assumed stock and logged `probe <be> FAILED
  (HTTP 404)` at every `--probe-interval` on all four boxes — honest output,
  useless question. So the probe walks a ladder ordered by what the ASK costs:
  `/completion` (raw prompt: no template, no conversation, no slot),
  `/v1/completions` (same ask, modern surface), `/v1/chat/completions` (the
  route real traffic already proved, at the price of a templated prefill and one
  synthetic conversation parked in a slot). The body's dialect follows the route
  (`n_predict` / `max_tokens` / `messages`+`max_tokens`), and NO dialect sends
  `model`: llama.cpp defaults to the loaded model and rejects a name it does not
  recognize, so a guessed alias fails for a reason unrelated to routes.
  - **Only "no such route" advances** (`404`/`405`/`501`). A transport failure
    or a `400`/`500` ENDS the attempt: the first is a box that is not answering,
    and walking three routes there would price a wedged backend at 3 ×
    `--probe-timeout` against a budget spec §8 pins per probe; the second is a
    route that exists and refused, which two more dialects would only bury.
  - **The route that answers is latched** (`probe_route_`), so the walk is paid
    once, and a stale latch (a backend replaced under llmp) is re-found by the
    same walk on the next probe — a wrong latch costs one slow probe.
  - **Every route refusing latches `probe_unsupported()`**, the `/props` and
    `/metrics` discipline (a fact about the build, so one-way): the app's ticker
    checks it before its cadence gate and stops asking. Four backends at
    `--probe-interval 5` is a log line per second per box, and an operator
    reading that cannot see the traffic it is supposed to describe.
  - **The ladder is one ASK**: `probing.requests` counts the question, not the
    POSTs, and a call that arrives already latched counts nothing — nothing
    reached the wire.
  - **Token count comes from the box, not the ask**: the answer's `timings` (or
    legacy `timing`) is preferred, and in the wall-clock fallback the rate is
    priced by `usage.completion_tokens` rather than `--probe-tokens`, because on
    the chat surface the ask is a CAP — a decode that met EOS early generated 4
    tokens, and dividing the asked 32 by the window would invent 8x the rate.
- Control-plane traffic uses dedicated **non-pooled** `probe`/`probe_post`
  conns (§2, bounded by `--probe-timeout`); only the request-path relay
  (proxy → pooled `http::Client`) uses keep-alive pooling. Nothing in this
  module's control plane rides the pool.

## 4. Acceptance Tests (BEFORE implementation) — against `mockllama` or a fake Client

`tests/llamacpp/` — prefer `mockllama` (see app-integration spec) once built;
until then a scripted fake `http::Client` (interface seam is NOT introduced in
http — instead test through mockllama on loopback).

- `test_health`: ok → healthy; 503 loading → unhealthy + err contains "Loading";
  conn refused → unhealthy "ConnectRefused"; recovery; consecutive counter text.
- `test_models`: union across 3 backends; duplicate id first-wins; refresh failure
  keeps stale doc; document shape matches OpenAI schema (field-by-field).
- `test_slots_parse`: golden payloads (idle/processing/paused; with/without
  prompt_id; extra unknown fields; empty array; non-array garbage → nullopt).
- `test_erase`: policy matrix — never erases processing/paused; erases idle with
  n_cache>0; 501 → warn-once + no retry; debounce timing on fake clock; erase
  failure (500) → logged, routing unaffected.
- `test_health_poller`: tick schedules probes for exactly `healthy-due` backends
  per interval; no probe storm when 2 backends down.
- `test_dual_cadence` (fake clock): healthy backends probed every
  `--health-interval`; after a backend fails, its next probe is at
  `--offline-probe-interval` (not the fast interval); probes stop while down
  beyond the offline cadence; on recovery it returns to the fast cadence;
  startup probes all Unknown backends once; `--health-interval 0` → zero probes.
- `test_probe_isolation` (three mockllama, one wedged via `--fail-hang` —
  accepts the TCP connection, never responds; accelerated `--probe-timeout
  0.3 --health-interval 1`): the wedged backend's probe transaction returns
  within probe-timeout + `test::latency` slack; **the other backends' probe
  cadence is unaffected within tolerance** (`test::latency` slack on the
  inter-probe gaps — the ≤ probe-timeout worst-case HOL bound holds); the
  wedged backend goes Unhealthy on probe timeout; when an iteration's total
  duration exceeds `--health-interval`, `EvAlert{probe_iteration_overrun}`
  fires **once** per down→overrun transition (recording sink: exactly one
  alert, no repeats while wedged, a new one only after a recovered→re-overrun
  cycle).
- **KV panel polling (`test_llamacpp_kv.cpp`, v0.3)** — `test_kv_poll_cadence`
  (first tick after the backend is Healthy reads once; a tick that is not due
  reads NOTHING; a down backend is skipped with its schedule DEFERRED rather than
  consumed and its last good read left to age; `--no-ui-slots` produces zero
  `/slots` traffic on identical wiring), `test_kv_501_latch` (state
  `unsupported`, note names the 501, exactly one read ever),
  `test_kv_stale_on_fail` (a failed read keeps the previous rows AND their
  instant, state `unavailable` + note; recovery replaces and re-dates),
  `test_kv_unwired_is_quiet` (no cache handed over ⇒ no `/slots` request on any
  tick, while health keeps working), `test_kv_trust_mode`
  (`--health-interval 0` disables probing but not the panel) and
  `test_kv_absent_is_explained_off` (an unseen backend reads back as `pending`
  with a zero instant, so "no read yet" stays distinguishable from "read, empty").
  Driven by `CannedServer` + a FAKE clock: cadence is schedule logic, and the
  scripted responses (501, 500-after-success) are things live mockllama cannot
  be asked to do mid-case.
- **Backend identity (`test_llamacpp_props.cpp`, v0.4)** — parse:
  `test_props_parse_strata` (the captured live document field-by-field — nested
  `default_generation_settings.n_ctx`, `total_slots`, `vision` — and the
  10 KB `chat_template` marker in NO output field), `test_props_parse_stock`
  (flat `n_ctx`, no `total_slots`: unreported keeps `-1`, never 0),
  `test_props_parse_tolerant` (wrong-typed fields read as unreported, an empty
  honest object is `Ok` with nothing `present()`, garbage and a non-object are
  `Failed`, and a transport failure is `Failed` NOT `Unsupported` — the two
  never share a code path), `test_props_absent_endpoint_latches` (404 AND 501
  latch after exactly one request each) and
  `test_props_500_is_failed_not_unsupported` (a flaky endpoint is asked again).
  Cadence, on the fake clock: `test_props_fetched_once_per_healthy_epoch`
  (first health fetches; ten thousand seconds of uptime fetch NOTHING more;
  down→up re-fetches and re-dates; a down backend is DEFERRED not consumed; an
  honest `{}` consumes the epoch so a {}-answering endpoint is not re-read
  forever) and `test_props_trust_mode_fetches_without_probing`
  (`--health-interval 0`: zero `/health`, exactly one `/props`). Failure
  memory: `test_props_failed_keeps_last_good_read` (state `unavailable`, note
  set, previous answer kept with its REAL age). Wiring:
  `test_props_no_cache_no_traffic` (unwired ⇒ no `/props` on any tick). Alert:
  `test_props_slot_mismatch_alert` (one alert per transition INTO disagreement,
  silent while it persists across reboots, latch clears when the fleet agrees,
  a NEW disagreement alerts again, routing untouched throughout) and
  `test_props_unsupported_never_alerts` (no `total_slots` = no operand). Live
  leg: `test_props_live_mockllama` parses the real binary's
  `--props-shape strata` bytes and latches on `--no-props-endpoint`.
- **Scoreboard polling (`test_llamacpp_metrics.cpp`, v0.4,
  `--ui-backend-metrics`)** — parse: `test_metrics_parse_strata` (the captured
  vendor document field-by-field — `live`/`totals`/`conversation_cache` — and
  the `__DECORATION_MARKER__` bytes of `requests[]`/`hardware_static` in NO
  output field, which is the parse-boundary proof rather than an assertion of
  trust), `test_metrics_parse_idle_nulls_are_not_said` (an idle box's `"tok_s":
  null` reads as unreported, never as a printed `0.0`), `test_metrics_parse_tolerant`
  (empty object = `Ok` + nothing `present()`; wrong-typed fields = unreported;
  garbage and `[1,2,3]` are `Failed`, NOT latched — a blip must not silence the
  panel forever). Latching: `test_metrics_absent_endpoint_latches` (404 and 501,
  one request ever each) and `test_metrics_prometheus_text_latches` (the third
  witness: a 200 whose body starts with `#`) against
  `test_metrics_500_never_latches` (asked again — 500 is a fact about now).
  Cadence, on the fake clock: `test_metrics_off_is_silent_on_is_cadenced`
  (flag off with the cache wired ⇒ ZERO `/metrics` bytes, the default's whole
  promise; flag on ⇒ one read, nothing until the interval, then one more),
  `test_metrics_down_defers_and_resumes` (no traffic while Unhealthy, the last
  good read still in the cache, the first read after recovery stamped at the
  recovery tick), `test_metrics_trust_mode_polls` (`--health-interval 0`: zero
  `/health`, one `/metrics` — trust mode trusts the scoreboard too), and
  `test_metrics_no_cache_no_traffic` (flag on, cache unwired ⇒ quiet). Failure
  memory: `test_metrics_failed_keeps_last_good_read` (`Unavailable`, note set,
  `requests` intact, `at` still the old instant) and
  `test_metrics_unsupported_latches_in_poller` (the poller-side latch: three
  ticks, one request, state and note from the latch). Live leg:
  `test_metrics_live_mockllama` parses the real binary's `--metrics-shape strata`
  bytes and latches once-ever on both stock realities (`none` ⇒ 404,
  `prometheus` ⇒ text/plain).
- **Rate-probe route ladder (`test_llamacpp_probe.cpp`, v0.5.2)** — discovery:
  `stock_answers_the_legacy_route_and_the_ladder_never_walks` (the cheap ask
  answers, so `/v1/completions` and `/v1/chat/completions` are never mentioned —
  a walk that continued past an answer would park a synthetic conversation in a
  slot for no information; the body carries `prompt`+`n_predict`+`stream:false`
  and NO `model` key), `v1_completions_is_the_middle_rung` (the chat surface is
  the LAST resort, not the first), and
  `chat_only_wrapper_is_found_once_and_then_latched` (the live wrapper's route
  table: two refusals then an answer, THREE POSTs counted as ONE
  `probe_requests`, each route in its own dialect — `messages` reaching chat and
  no `prompt` there — and the second probe making exactly one request to the
  latched route). What does NOT advance: `a_route_that_exists_and_refuses_ends_
  the_attempt` (a 400 names the box's own sentence and latches nothing, while a
  501 — a compiled-out surface — does advance) and
  `a_backend_that_never_answers_costs_one_connection` (ConnectRefused: the
  ladder walks routes, not health, so a wedged box costs one `--probe-timeout`).
  Latching: `no_probeable_route_latches_and_is_never_asked_again` (the verdict
  names all three routes and their codes; a second call reaches no route and
  does not even count as an ask — a `probing` ledger growing on a permanent
  answer is a ledger lying about work that did not happen) and
  `a_stale_latch_is_refound_rather_than_trusted` (the route table flips under the
  latch: one slow probe, re-latch, cheap again). Accounting:
  `the_wall_fallback_prices_the_tokens_the_box_reports` (no `timings`, `usage`
  says 4 decoded of the 32 asked ⇒ 4 tok/s, because a chat ask is a CAP; nothing
  reported ⇒ the ask is the only number; a zero window is a FAILURE, not an
  infinite rate; `tokens < 1` refuses before the wire). Live leg:
  `the_ladder_works_on_real_builds_in_both_directions` runs both route tables on
  the real binary (`--no-completion-endpoint --no-v1-completions-endpoint` is the
  wrapper; no flags is stock) and checks the rate is the box's own decode
  accounting rather than the wall clock.
- **KV panel concurrency (`test_llamacpp_kv_concurrent.cpp`, v0.3, `concurrency`
  label ⇒ runs under TSan)** — `test_kv_reader_vs_writer` (the `/stats` gauge pull
  reads the cache while the poller writes it: an `Ok` entry is never a state/rows
  mismatch, the row count varies per response so a torn read cannot hide behind a
  constant shape, and a second key is put/got from the writing thread so the map's
  own structure races too) and `test_latch_two_writer_threads` (the shared 501
  latch driven from two threads the way the app drives it — KV read on T4,
  `erase_idle_slots` on T3, each past its debounce: at most ONE `/slots` request
  per thread and then silence forever). The second case's assertions pass whether
  the latch is atomic or not; it is there for the TSan report, so it depends on
  the phase failing on reports (§4.4 Verification).
- **Scoreboard concurrency (`test_llamacpp_kv_concurrent.cpp`, v0.4, same
  `concurrency` label)** — `test_metrics_reader_vs_writer`: L12 carries 21 numbers
  and a string through one copy-out, so the payload is built INTERNALLY COHERENT
  (`prompt_tokens` exactly 10× `requests`, `reused` 9×, and an idle answer
  carrying no `tok_s` at all — the vendor's own null), which turns a torn read
  into an arithmetic mismatch instead of a shrug. Same shape as the KV case above
  including the second-key put/get, because the map races and not just one entry.

## 5. Agent Brief

You own `src/llamacpp/` and `tests/llamacpp/`. Coordinate with the mockllama
owner (app-integration) early — mockllama must implement the surface above
(switchable flags: `--slots N`, `--fail-health`, `--no-slots-endpoint`,
`--fail-hang` for the wedged-probe isolation test). Keep
llama.cpp-specific knowledge inside this module only; core/proxy must stay
llama-agnostic so other backends (vLLM etc.) can be added later by writing a
sibling adapter.

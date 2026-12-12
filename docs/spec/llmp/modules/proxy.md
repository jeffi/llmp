# Module — proxy

Depends on: `util`, `json`, `http`, `core`, `status`, `llamacpp` (per llmp-spec
§10 — `ModelRegistry` access is the sole reason; §5.5 C16). Thin orchestration
layer implementing the request lifecycle (llmp-spec §4.3). All decisions
delegated to `core`; this module owns sequencing, byte movement, and error
translation.

## 1. Public API (frozen signatures)

### `<llmp/proxy/pipeline.hpp>`
```cpp
namespace llmp::proxy {
class Pipeline {
 public:
  struct Deps {
    core::Router& router; core::AffinityIndex& affinity;
    core::BackendRegistry& registry; llamacpp::ModelRegistry& models;
    status::StatusModel& status_model;      // /stats snapshot source (§5.4)
    const util::Options& opts;
    std::map<std::string, http::Client*> clients_by_backend;  // keyed by name
    std::atomic<bool>& stop_requested;
    // M6a (modules/perf.md §5, decision #33). Both null (default) ⇒ behavior
    // byte-identical to v0.1.1 (no fan-out tap; /stats carries no "perf").
    status::StatusSink* event_tap = nullptr;  // receives every event too
    const perf::PerfModel* perf = nullptr;    // merged as /stats["perf"]
    // Display-only /stats envelope values (version, the address ACTUALLY bound,
    // uptime, dashboard config). Filled by the app AFTER listen() — which is why
    // the Pipeline is constructed after the socket is bound (§1.4 order): the
    // envelope must not need a mutable meta the handler could read mid-update.
    status::StatsMeta meta;
  };
  explicit Pipeline(Deps);
  void handle(http::Request&&, http::Server::Sink&);   // the http::Server handler

 private:
  Deps deps_;
  status::FanoutSink bus_;   // every emit: StatusModel + tap when wired
  ui::StreamSlots streams_;  // live SSE streams vs --ui-max-streams
};

// Extracted pieces exposed for unit testing:
struct Classified {                 // step 2–3 of the lifecycle
  enum class Kind {
    ChatCompletions, Completions,   // the proxy lanes
    Models, Health, Stats,          // served locally, JSON
    StatsStream,                    // GET /stats/stream (SSE, v0.3)
    Ui,                             // GET /ui + the embedded assets (v0.3)
    Index,                          // GET / → 302 /ui (v0.3)
    Unknown
  };
  Kind kind; bool wants_stream;     // body.stream == true — honored for BOTH
                                    // chat and completions (same relay path);
                                    // false for non-proxyable kinds
};
Classified classify(const http::Request&);
struct StatsQuery {                  // GET /stats?... (llmp-spec §5.3, v0.3)
  uint64_t since = 0;                // events[] starts after this delivery seq
  bool full = true;                  // false for ?view=core
  bool want_events = false;          // ?since= was present at all
};
StatsQuery parse_stats_query(std::string_view query);  // junk ignored, never 400
std::variant<json::Value, std::string /*400 msg*/> parse_body(
    const http::Request&, size_t max_json_bytes);
void translate_reject(core::Reject, std::string_view detail,
                      int& status, json::Value& body);   // 429/503 OpenAI-shaped
}
```

### `<llmp/proxy/ui.hpp>` (v0.3 — the dashboard component of `proxy`)
```cpp
namespace llmp::proxy::ui {
// Live SSE streams, counted so --ui-max-streams holds ACROSS handler calls. A
// CAS counter, not a mutex: it is one integer and the hot path is a connect.
// Pipeline owns one (per-process, like the Pipeline itself), so a test harness
// cannot forget to wire it and get an uncapped stream.
class StreamSlots {
 public:
  explicit StreamSlots(int cap);    // cap < 0 clamps to 0
  bool acquire();                   // +1 when below cap; false = at cap → 503
  void release();                   // pairs with every successful acquire
  int active() const;
};
// The READ lane (llmp-spec §5.3): accepts EITHER an API key OR the dashboard
// token, constant-time, never echoed. Nothing here authorizes a mutation — that
// is the API-key lane, where the dashboard token is deliberately refused.
bool read_authorized(const http::Request&, const util::Options&);
// /ui + the three embedded assets (exact-match table, no path resolution). The
// document gets the token substituted into its <meta>; the assets are fixed
// bytes carrying no secret, which is what lets them be cached while /ui is not.
void serve_document(const util::Options&, http::Server::Sink&, std::string_view path);
}
```

`src/proxy/src/ui_internal.hpp` is the module-internal seam (same role as
`status_internal.hpp` there): `respond_error` (so ui.cpp and pipeline.cpp cannot
grow two error shapes), `stats_document(deps, query, now, &newest_seq)` — **the
one builder** behind `GET /stats`, every `snapshot` frame and every `tick` frame,
so the two envelopes can never disagree about what the payload is — and
`serve_stats_stream(deps, req, sink, slots)`, which blocks its connection worker
for the life of the stream.

## 2. Behavior Notes (normative)

Routes + methods (llmp-spec §8): `POST /v1/chat/completions`,
`POST /v1/completions` → proxy pipeline; `GET|HEAD /v1/models` → ModelRegistry
doc; `GET|HEAD /health` → llmp's own health `{"status":"ok"}` always 200 (even
if all backends down — llmp is up; backend status lives in `/stats`);
`GET|HEAD /stats` → `status::render_stats(status_model.snapshot(now))`
(llmp-spec §5.3/§5.4), plus the `"perf"` section from `deps.perf` when that
pointer is set (§5.6, decision #33); wrong method on a known path → 405 + `Allow`; anything
else → 404 OpenAI-shaped error body. Unknown `/v1/*` paths are NOT forwarded
to backends in v1 (explicit non-goal; avoids surprise surfaces).

v0.3 adds the dashboard routes on the same handler: `GET /` → 302 `/ui`,
`GET|HEAD /ui` + `/ui/app.css` + `/ui/app.js` → the embedded assets, `GET
/stats/stream` → SSE. `classify` is the single route table (§1 `Kind`), so a
route cannot be authenticated on one path and served by another; the
non-proxy kinds return **before any status emit**, which keeps a 2 s-polling
dashboard from spamming the console `done` log (it does inflate `clients_active`
by its own connection — honest: it is a connection to llmp).

Pipeline sequence (chat/completions; completions identical modulo digest):

1. Auth, by lane (llmp-spec §8). `/v1/*`: if `opts.api_keys` is non-empty, check
   `Authorization: Bearer <key>` against the list (constant-time compare, every
   key, no short-circuit) → else 401. `/stats` + `/stats/stream`: **either** an
   API key **or** `opts.ui_token` (`ui::read_authorized`). `/health`, `/`, `/ui`
   and the assets: no credential. Neither list populated ⇒ that lane is open —
   including `/stats`, which has been unauthenticated since v0.1. The key list is
   populated from `$LLMP_API_KEY` and/or the deprecated `--api-key` flag
   (spec §9.1); the token from `$LLMP_UI_TOKEN` / `--ui-token`, or minted by the
   app (§ modules/app-integration.md §1).
2. Parse body JSON (inspection only; raw bytes forwarded later — never re-encode).
   Malformed JSON → 400. `model` field recorded (string or missing).
3. `canonical_prompt(body)` → nullopt (missing `messages`/`prompt`, non-object)
   → 400 `invalid_request_error` (nothing routed). Else
   `core::make_digest(body, opts.prefix_block)`; resolve session:
   `AffinityIndex::resolve` (deepest hit) → else new id
   `session_id_for_digest`. Identity is digest-derived only — a client-sent
   `X-LLMP-Session` *request* header is ignored (llmp-spec §6.4); a growing
   conversation re-binds via the §6.3 replace rule.
4. `classify` + `wants_stream` (§1: stream honored for both chat and completions).
5. `router.acquire({session, digest, model, now(), exclude}, opts.queue_timeout,
   cancel)` where `cancel` = lambda composing `stop_requested ||
   sink.probe_hangup()` (§7.2 — queued-client hangup releases the ticket). On
   `Reject` → `translate_reject` → 429 (QueueTimeout/BoundFull, with
   `Retry-After: 1`) /
   503.
6. `affinity.index(session_id, digest, lease.backend(), now)`;
   `affinity.add_ref(session_id)`. Emit `EvRequestStart`, copying the Lease's
   `tune_stamp()` onto the event's `tune_*` fields when it is stamped (M7.1,
   decision #40): core knows the fact only under L3, the Lease carries it out,
   and the proxy is its ONLY writer — a copy, never a recomputation, so what
   the log says the decision knew is what the decision actually knew. An
   unstamped Lease (every tier below `measured`, every path that made no
   choice) emits exactly the pre-audit record.
7. Forward: path on backend = backend cfg path-prefix joined with original path
   (§8 grammar); headers rebuilt: `Host` from backend cfg,
   `Authorization` = backend key (v1: none), `Content-Type/Accept` copied from
   client, `X-Forwarded-For` appended, `X-LLMP-Session: <id>` (toward backend,
   debug), connection kept; body = raw request bytes.
8. Relay: `post_stream`. Head → `Sink::write_head(status + backend headers minus
   hop-by-hop: Connection, Transfer-Encoding, Keep-Alive)` + append
   `X-LLMP-Backend: <name>` (unless `send_backend_header` off). Chunk callback →
   `Sink::write_chunk` verbatim, feeding `SseObserver` (event count, `[DONE]`).
   **`usage`/`timings` extraction is proxy-owned (C7b):** at stream end (or on
   buffered completion), parse the last `data:` payload / body with `llmp::json`
   best-effort and read `timings.predicted_per_second` if present — parse
   failure is silent (fall back to computed t/s). The same parse captures the
   C7c perf signals `timings.prompt_n/prompt_ms/cache_n` for the extended Done
   record (modules/perf.md §5, decision #33) — absent keys stay "not reported"
   (-1) end to end. Emit `EvRequestProgress`
   **throttled to ≥ 1 s intervals** per request with the cumulative event count
   (status line t/s source). `client_gone` → set cancel flag → `RecvEof`
   upstream treated as clean abort (`client_aborted`).
9. Complete: `drop_ref`; emit `EvRequestDone` with `tps` = backend-reported
   `timings.predicted_per_second` if captured, else tokens/(dur after first
   token) (StatusModel files it into the per-backend ring); `k_admit`/`k_end`
   sampled from `Router::snapshot` — active slots incl. self, right after
   admit and right before lease release (C7c, modules/perf.md §3); lease
   released (dtor); `affinity.touch(session, now)`.

Retry (§7.3): on `Client::Error` in {ConnectRefused, ConnectTimeout, ConnectDns,
SendFailed, BadResponse, RecvEof, RecvTimeout} **before head received**, release lease, append the attempted backend
to `RouteRequest::exclude`, `acquire` again (total attempts ≤ `--retries`;
excluded backends are never candidates, incl. in queues). Event shape: one
`EvRequestStart` **per attempt**, one `EvRequestDone` with `retried=true`.
429/5xx **received as head** are relayed to the client verbatim (a backend's 429 is
informational, not llmp's queueing failure). After head: no retry, stream
terminated, recorded `upstream_failed`.

Error body format everywhere (llmp-generated): OpenAI-shaped
`{"error":{"message":..., "type":..., "code":...}}` with type
`llmp_queue_timeout` / `llmp_no_backends` / `invalid_request_error` / `authentication_error`.

Concurrency guards: worker threads capped by `Server::set_limits`; a worker blocked
in queue holds no connection-pool socket. Shutdown: `stop_requested` checked at
queue entry and cancel-flagged mid-wait (Reject::Shutdown).

### The status stream (`GET /stats/stream`) — normative mechanics

- **It pins a worker, deliberately.** A stream is not a cheap poll: the
  connection worker lives as long as the browser tab. That is the whole reason
  `--ui-max-streams` (default 4, validate()-checked below `--max-clients`) exists
  and answers 503 + `Retry-After` rather than queuing: the dashboard must never
  starve the proxy of the pool that serves inference. `--ui-stream-max-age`
  (default 1 h) rotates connections so a leaked tab cannot hold a slot forever.
- **Backpressure is honesty.** The loop writes on the worker with
  `Sink::set_write_abort(pred)` consulted before every socket write, where `pred`
  is "stop requested, or the peer is gone" — including a non-blocking
  `probe_hangup()`, because a peer that stops reading (frozen tab, slept laptop)
  leaves the socket writable until the kernel says otherwise, and without the
  probe the worker would sit out the pinned 30 s write budget holding a stream
  slot. The wait between frames is sliced in 100 ms polls so a gone peer is
  noticed within a slice. It is NOT the ticker's self-pipe: a second reader there
  would steal that wake and delay the ticker for no benefit.
- **The age limit is not a write abort.** Folding `--ui-stream-max-age` into the
  same predicate refuses the farewell comment AND the chunked terminator: the
  peer is left with a truncated transfer (curl exit 18) instead of a clean close
  it can reconnect from. A reader must be able to tell "the server rotated this
  connection" from "the bytes were lost".
- **Frame cadence.** `snapshot` on connect, every 10 s, and whenever the ring
  wrapped under this reader; `event` the moment a record lands; `tick`
  (`?view=core`) every `--ui-interval`; `: ping` every 5 s so an idle channel
  still proves itself alive. `id:` is the delivery `seq`, and it is taken from the
  same ring read that produced the frame's `events[]` — advancing a cursor from a
  second read could skip past events the frame never carried, and a lost event
  never comes back.
- **A cursor from a previous run is not a resume point.** `seq` restarts at 1 on
  restart, so `Last-Event-ID` ahead of `events_newest()` is treated as no cursor
  at all: resuming from it would freeze the reader's log forever.
- **GET only.** A HEAD stream would discard every frame (the Sink HEAD rule) while
  still spinning a worker with no backpressure — a way to burn capacity with no
  output, so it is not offered.
- `--no-ui` makes `/`, `/ui`, the assets and `/stats/stream` 404. `/stats` is
  served either way: the push channel is the optional part, the data is not.

## 3. Acceptance Tests (BEFORE implementation) — loopback against `mockllama`

`tests/proxy/` (two mockllama instances + hand-built Pipeline in test main):
- `test_classify_parse`: routes matrix incl. trailing-slash, query strings
  (`?foo`), unknown paths 404; `stream` detection; malformed/oversize body 400;
  non-JSON content-type but valid JSON still parsed.
- `test_auth`: keyless open; single key good/bad/missing/non-Bearer → 401 shape;
  `/health` exempt.
- `test_relay_nonstream`: status + body bytes preserved verbatim, header set
  equal modulo hop-by-hop removal + `X-LLMP-Backend` (preservation invariant,
  llmp-spec §8 — framing may be re-encoded, content may not); backend 4xx/5xx
  pass-through verbatim; CL-backend → llmp CL-or-chunked both legal, body
  equal; HEAD to llmp endpoints → no body.
- `test_relay_stream`: SSE event-exact relay incl. `: ping` comments and `[DONE]`;
  inter-chunk latency < 25 ms behind mockllama emission; usage/`sse_events` land in
  RequestRecord via /stats.
- `test_no_client_identity`: a client-sent `X-LLMP-Session` request header is
  ignored for routing (identity is digest-derived only, llmp-spec §6.4); the
  header llmp forwards toward the backend carries the *computed* id
  (mockllama `--echo-session` observes it).
- `test_prefix_affinity_e2e`: 3-turn growing conversation → all turns same backend
  even after another agent consumed that backend's slot (queued); new divergent
  agent → different backend when capacity exists; compaction (shorter prefix after
  long one) rebinds.
- `test_retry`: backend A refuses connect before head → retried to B, client sees
  B's response, `X-LLMP-Backend: b`; all-attempts-exhausted → 502 OpenAI-shaped;
  head-then-midstream-fail → truncated client stream, no retry.
- `test_queue_e2e`: mockllama `--hold` (never completes) saturates slots; N+1th
  request waits; timeout → 429 with `Retry-After: 1` + `llmp_queue_timeout` type;
  `--bound-full-policy spill` variant lands on other backend.
- `test_client_abort`: client closes mid-stream → upstream conn closed (mockllama
  observes conn drop), lease released (next queued request admitted promptly),
  record `client_aborted`.
- `test_models_health_stats`: /v1/models union doc; /health 200 with all backends
  down; /stats shape per llmp-spec §5.3 incl. queue depth while backlogged.
- `test_status_events`: with a recording StatusSink — full lifecycle event
  sequence per request (Start → Progress×n → Done), progress throttle ≥ 1 s,
  Done carries backend-reported timings tps when mockllama emits it; bind event
  reason correctness (header vs prefix vs load).
- **`test_ui` (v0.3)** — the dashboard lane, over raw sockets (a stream has no
  end, so an HTTP client that waits for one is useless here): `/` → 302 `Location:
  /ui`; `/ui` 200 with the CSP/`no-store`/`nosniff` head, the token substituted
  into its `<meta>`, the placeholder gone and the **API key absent from every
  byte**; the two assets 200 with their own content types and no secret in them;
  `HEAD /ui` head-only; `/ui/app.wasm` and `/ui/../ui/app.js` both 404 (there is
  no path resolution to traverse). The **lane table in both directions**: `/stats`
  401 uncredentialed / with a wrong credential, 200 with the key **or** the token;
  `/v1/chat/completions` 401 with the token and 200 with the key; `/v1/models`
  key-only; `/health` always 200. An **open server leaves `/stats` open** (the
  v0.1 behaviour is a compatibility promise, not an accident). Stream: head
  (`text/event-stream`, chunked, `no-store`), `retry:` before any data frame,
  `snapshot` = the whole document incl. `events`/`capabilities` with an `id:`,
  then `event` per status event and `tick` carrying only `?view=core`;
  `Last-Event-ID` resume returns strictly the events after the cursor, and a
  cursor ahead of `events_newest()` re-baselines instead of freezing. Cap:
  `--ui-max-streams 1` → 503 + `Retry-After` naming the flag while `/stats` keeps
  answering, and the slot is released once the gone peer is noticed (otherwise a
  dead tab holds one forever). `--ui-stream-max-age` ends the body **cleanly** —
  farewell comment, then `0\r\n\r\n`. `--no-ui` 404s the page and the stream and
  still serves `/stats`.
- **`test_dashboard_lane` (integration, real `llmp` binary)** — the two things
  only app wiring can get wrong: the token is **minted** (32 hex, printed exactly
  once, known to no one else in the test), reaches the page, and cannot spend
  inference; and `/stats "clients_active"` is a real gauge — a held-open stream
  raises it to ≥ 2 (the stream + the reader), and it falls back when the caller
  leaves. A third case walks the KV chain with default flags (poller →
  `SlotsCache` → gauge pull → document: state `ok`, one row per advertised slot,
  a non-negative age) and then restarts with `--no-ui-slots` to pin that the
  fields report `off` / `-1` / no rows rather than vanishing; a fourth restarts
  with `--no-ui` to pin the coupling decision — `/ui` 404s while `/stats` still
  carries rows and `meta.ui_slots` stays true next to `meta.ui` false, because
  `--no-ui` is a serving flag and `--ui-slots` feeds the document. It also pins
  why the harness's own unauthenticated health poll must carry a credential once
  a port has one — and why `stats_client()` must be reset between two servers,
  since it caches the connection it opened first.

## 4. Agent Brief

You own `src/proxy/` and `tests/proxy/`. Sequence FIRST the cheap tests
(classify/auth/errors), then relay, then affinity e2e. Do not add policy logic
here — if a test needs a routing decision changed, change `core` + its spec note,
not an if-statement in the pipeline. Coordinate mockllama feature requests with
the app-integration owner.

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
  };
  explicit Pipeline(Deps);
  void handle(http::Request&&, http::Server::Sink&);   // the http::Server handler
};

// Extracted pieces exposed for unit testing:
struct Classified {                 // step 2–3 of the lifecycle
  enum class Kind { ChatCompletions, Completions, Models, Health, Stats, Unknown };
  Kind kind; bool wants_stream;     // body.stream == true — honored for BOTH
                                    // chat and completions (same relay path);
                                    // false for non-proxyable kinds
};
Classified classify(const http::Request&);
std::variant<json::Value, std::string /*400 msg*/> parse_body(
    const http::Request&, size_t max_json_bytes);
void translate_reject(core::Reject, std::string_view detail,
                      int& status, json::Value& body);   // 429/503 OpenAI-shaped
}
```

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

Pipeline sequence (chat/completions; completions identical modulo digest):

1. Auth: if `opts.api_keys` non-empty and path ∉ {/health}, check
   `Authorization: Bearer <key>` against the list (constant-time compare, every
   key, no short-circuit) → else 401. The list is populated from `$LLMP_API_KEY`
   and/or the deprecated `--api-key` flag (spec §9.1).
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
   `affinity.add_ref(session_id)`. Emit `EvRequestStart`.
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

## 4. Agent Brief

You own `src/proxy/` and `tests/proxy/`. Sequence FIRST the cheap tests
(classify/auth/errors), then relay, then affinity e2e. Do not add policy logic
here — if a test needs a routing decision changed, change `core` + its spec note,
not an if-statement in the pipeline. Coordinate mockllama feature requests with
the app-integration owner.

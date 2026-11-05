# llmp — architecture (engineer onboarding)

Condensed from [`docs/spec/llmp/llmp-spec.md`](spec/llmp/llmp-spec.md) — the
binding contract. This doc maps the territory and points at the normative
sections; where they disagree, **the spec wins** and this doc is stale.
Per-module detail lives in [`docs/spec/llmp/modules/`](spec/llmp/modules/).

## 1. Shape of the thing

Single C++20 binary, zero runtime dependencies, no TLS. llmp sits between
OpenAI-API clients (OpenCode et al.) and N heterogeneous `llama-server`
backends, adding **prefix-affinity routing** (keep a conversation on the
backend holding its KV cache), **capacity-aware admission** (never exceed
`-np N` slots; queue politely), and **speed-weighted placement**. Target
scale: ~20 users, ≤ ~10 backends, low hundreds of concurrent streams
(spec §1) — thread-per-connection plus one core lock is deliberate at that
scale.

| # | Module | Depends on | One-line role |
|---|---|---|---|
| 1 | `util` | — | args, logging, time, signals |
| 1 | `json` | — | order-preserving JSON value/parse/dump |
| 1 | `status` | util, json | event bus + views (console/JSONL/stats) |
| 2 | `http` | util | server (thread-per-conn) + pooled client |
| 2 | `core` | util, json, status | registry, affinity index, router, **L3** |
| 3 | `llamacpp` | util, http, core, status | adapter: `/health`, `/slots`, `/props`, erase |
| 3 | `proxy` | all of the above | pipeline: digest → route → relay |
| 4 | `app` | all | wiring only (`src/app/main.cpp`) |
| 4 | `mockllama` | http, json | test double for scenario suites |

(§10 dependency table; `status` never calls back into core/proxy — emitters
depend on it, not vice versa.)

## 2. Data model

```
                     OpenAI client (OpenCode, curl, …)
                              │ HTTP/1.1 keep-alive
                              ▼
                ┌──────────────────────────────┐
                │ http::Server  T1 accept → T2 │  L1 conn registry (leaf)
                └───────────────┬──────────────┘
                                ▼
        ┌───────────────────────────────────────────┐
        │ proxy::Pipeline (per request, T2 worker)  │
        │  route+auth → parse JSON (inspect only)   │
        │  → PromptDigest: canonical text +         │──► 400 if undigestible
        │    checkpoint chain (deepest hit =        │       (spec §6.1)
        │    SessionKey)                            │
        │  Router::acquire(...) → Lease             │
        │  index(session, digest, backend)          │
        │  relay raw bytes (SSE flush-per-read) ────┼──► invariant: body/
        └──────┬──────────────────────┬─────────────┘    status/headers
               │ pooled POST          │ EvictSink notices (C10)
               ▼                      ▼                  verbatim (§8)
   http::Client pool (L2/backend)   ticker → Adapter::erase_idle_slots (/slots)
               │
               ▼                              ┌─────────────────────────────────┐
      llama-server × N ◄──────────────────────┤ core::Router  —  ALL under L3   │
      (health poller T4 probes                │  BackendRegistry  (health FSM)  │
       /health + /v1/models on dedicated      │  AffinityIndex:                 │
       conns bounded by --probe-timeout)      │    checkpoints → sessions →     │
                                              │    bindings (session→backend)   │
                                              │  wait queues = ticket records   │
                                              │  StaticWeightPolicy (§7.1)      │
                                              └─────────────────────────────────┘

  every module emits StatusEvents ──► status::StatusModel (L4, event bus)
                                        │  T5 ViewThread (blocking stderr
                                        │  never stalls workers)
                                        ├─► ConsoleStatusView  (stderr lines)
                                        ├─► JsonlEventView     (--log-json)
                                        └─► /stats renderer    (GET /stats)
```

Raw request/response bytes are relayed **unmodified**; JSON is parsed for
inspection only — session key, model, stats (spec §4.3 invariant). The
`StatusModel` is the single source of observability truth: console, JSONL,
`/stats`, and any future dashboard are all just Views (§5.4).

## 3. Threading & concurrency (normative summary — spec §4.4)

| # | Thread | Shutdown join |
|---|---|---|
| T1 | main → accept loop | 1st (`Server::stop()` + join) |
| T2× | connection workers (cap `--max-clients`) | 2nd (drain ≤ 30 s, then unblock) |
| T3 | maintenance ticker (TTL/LRU sweep, conn reap, EvictSink drain) | 3rd |
| T4 | health poller (serial probes; one wedged backend can’t starve others) | 4th |
| T5 | status views (`status::ViewThread`) | 5th — last, logs its own retirement |

All threads owned/joinable; `detach()` prohibited. Shutdown: set
`stop_requested` → wake → ordered joins.

Locks: **L3 (Router) is the single core lock** — registry state, affinity
index, tickets, health FSM all nest under it; the kernel never blocks under
it. L1 (server conns), L2 (per-backend conn pool), L4 (StatusModel), L5
(logger), L7 (model registry) are leaves; L6 (EvictSink queue) pushable from
under L3; L8 (per-waiter ticket condvar slot) is touched only after L3 is
released. The proxy hot path holds L3 for decisions only — never across
socket I/O, never while an `AdmitFn` runs. Full inventory + acquisition order:
spec §4.4; a patch adding a thread or lock amends §4.4 **first**.

## 4. Ticket-first queue (spec §7.2)

Every admission goes through `Router::try_acquire`: immediate `Lease`, or the
request becomes a **ticket** in a FIFO (global, or the per-backend *bound*
FIFO when the session already has a home). The ticket’s `AdmitFn` is the
**only** later outcome channel and fires exactly once — `Lease`,
`QueueTimeout` (→ 429 + `Retry-After: 1`), or cancel (hangup/shutdown). One
ticket sequence numbers waiters across all queues, so FIFO order survives
re-acquires. Bound tickets **own their backend’s releases**: on a slot free
at X, X’s bound-queue head goes first (affinity outranks global FIFO *on that
backend*; unbound waiters aren’t starved — bound queues only eat their own
backend’s capacity). `Spill` re-scores excluding the bound backend; `Reject`
→ immediate 429. Every wake source runs one **admission pass** with all
`AdmitFn`s firing after L3 is released. Queued clients: idle timeout
suspended, hangup probed ≤ 250 ms slices, `--queue-timeout inf` waits until
shutdown/hangup/all-down.

## 5. Digests & canonicalization (spec §6)

- **Canonical text = body minus volatile keys** (`stream`, `max_tokens`,
  sampling params, `stop`, `user`, … plus any `llmp_*` key). Blacklist
  semantics: unknown/future keys DO affect the digest. Key order is the
  parsed order — no sorting. Chat form joins messages
  (`role 0x00 content 0x01`, `name 0x02`, tool-call fields + `0x03`,
  messages split by `0x04`) then template-affecting body members (`tools`,
  `response_format`, `reasoning`, …). Sampling-param churn keeps the cache;
  tool/message changes break it — matching what llama.cpp would re-render.
- **Checkpoint chain:** 128-bit hashes (FNV-1a ‖ wyhash-style mix) at every
  `--prefix-block` bytes; lookup walks deepest → shallowest and takes the
  deepest hit. Ties between co-anchored bindings resolve by deepest own-chain,
  else re-place by load.
- **Identity is derived, never declared** (§6.4): session id = `p<hex>` of the
  full digest; sent *outbound* as `X-LLMP-Session` for debug only.
- **Bind at admit, refresh at finish**; a divergent prefix REPLACES the
  session’s chain; sweep evicts at `--session-ttl` / LRU past
  `--max-bindings` (§6.3).

## 6. Health state machine (spec §7.4)

```
                 probe /health ok                 successful probe 200
      ┌─────────┐ ────────────────► ┌─────────┐ ────────────────────► ┌─────────┐
      │ Unknown │                   │ Healthy │                       │ Healthy │
      └─────────┘ ◄── startup probe └─────────┘                       └─────────┘
                                    │  ▲
        probe fail / request-path   │  │  only trigger:
        connect fail before head    ▼  │  GET /health 200
      (immediate — no failure      ┌─────────────┐   slow re-probe
       counter; Unknown is never    │ Unhealthy   │ ── every --offline-probe-interval
       a candidate)                 └─────────────┘   (default 60 s; Healthy cadence
                                                      is --health-interval 15 s)
```

On Healthy→Unhealthy: evict that backend’s bindings (its KV died with it —
affinity would be a lie), clear `warm_holder`, emit `EvBackendState` +
`down_since`. All-down: 503 `llmp_no_backends` + queued waiters released
after grace. Recovery rejoins as a cold backend. Request-path failures mark
unhealthy *immediately* (failure-driven, §7.3).

## 7. Where to read next

| topic | normative source |
|---|---|
| CLI surface, exit codes | spec §9 (+ README CLI reference) |
| `/stats` pinned field list | spec §5.3 |
| HTTP limits/framing, fd budget | spec §8 |
| Event types, console format | spec §5.4, `modules/status.md` §3 |
| Router API / ticket kernel | `modules/core.md` |
| llama.cpp control plane | `modules/llamacpp.md` §1–2 |
| Scenario suite (behavioral contract) | `modules/app-integration.md` §3 |
| Real-hardware acceptance | `modules/app-integration.md` §4 + `scripts/` |
| Future hooks (measured routing, ssh supervisor, dashboard) | spec §12 |

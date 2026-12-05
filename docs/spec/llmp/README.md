# llmp — LLM Proxy / Load Balancer for llama.cpp

Planning documents for **llmp** ("l-limp"), a C++20, zero-dependency LLM proxy/gateway/
load-balancer for heterogeneous llama.cpp backends.

**Target scale:** initially 1 operator; target ~20 users, up to ~10 backends;
worst-case concurrent streams in the low hundreds. v1 is explicitly **not**
optimized for 1000s of connections (tracked as the v2 driver — see decision
log #17 and the sanctioned poll/reactor migration).

## Document Map

| File | Contents |
|---|---|
| [llmp-spec.md](llmp-spec.md) | Master spec: requirements, architecture, behavior, CLI surface, threading, milestones |
| [modules/00-infra.md](modules/00-infra.md) | Shared infrastructure: git repo layout, CMake, CTest, testkit harness, CI (build **first**) |
| [modules/util.md](modules/util.md) | `util` — logging, time, string helpers, Options aggregate, CLI parser |
| [modules/json.md](modules/json.md) | `json` — JSON parser/DOM/serializer |
| [modules/status.md](modules/status.md) | `status` — event bus (Model/View), console status lines, JSONL stream, /stats renderer |
| [modules/http.md](modules/http.md) | `http` — sockets, HTTP/1.1 server & client, SSE observation |
| [modules/core.md](modules/core.md) | `core` — backends, affinity index, router, leases, queues, policies (pure logic, no I/O) |
| [modules/llamacpp.md](modules/llamacpp.md) | `llamacpp` — health polling, /slots monitoring, slot erase |
| [modules/proxy.md](modules/proxy.md) | `proxy` — request pipeline, streaming relay, retry |
| [modules/perf.md](modules/perf.md) | `perf` — self-tuning performance model (M6a, observe-only) |
| [modules/app-integration.md](modules/app-integration.md) | `app`, `mockllama` test server, integration tests, real-hardware test scripts |

## Decision Log (agreed during planning discussion)

1. **No dependencies:** HTTP/1.1 server + client, JSON, CLI parsing all hand-written
   from scratch using only the C++20 standard library and BSD sockets.
2. **Concurrency:** thread-per-connection with blocking sockets on both server and
   client sides. Small shared state behind mutexes/condvars. No reactor/async.
3. **Client identity / affinity:** *prompt-prefix affinity only*. llmp observes
   the prefix-growing nature of conversations (turn N+1 contains turn N) and
   binds `prefix → backend` itself, mirroring llama.cpp's LCP slot matching at
   the proxy level. No client-declared identity: client IP is **not** identity
   (one OpenCode instance runs many agents), and the once-planned
   `X-LLMP-Session` header override was **removed** (#19 — OpenCode can only
   send static per-provider headers, which would collapse all conversations
   into one pinned session).
4. **All backends full:** FIFO queue with `--queue-timeout` (seconds; `inf` = wait
   indefinitely). HTTP 429 on timeout.
5. **Routing:** static per-backend weights (`speed`, `slots`) from CLI; scoring
   models concurrency degradation and warm-cache reservation (matches the
   jaguar/taddy motivating example). Router is a strategy interface so a
   measured-tokens/sec policy can be added later without refactoring.
6. **API surface (v1):** OpenAI only — `POST /v1/chat/completions`,
   `POST /v1/completions` (streaming + non-streaming), `GET /v1/models`,
   `GET /health`, `GET /stats`. No Anthropic, no embeddings, no rerank.
7. **Testing:** tiny home-grown test harness (testkit), spec-first TDD per module,
   mock llama.cpp server (`mockllama`) for hermetic integration tests; optional
   real llama.cpp topology on local hardware (64 GB Metal Mac, small models).
8. **Slot cleanup:** a non-issue for correctness — llama.cpp LRU-evicts and never
   errors on "too many sessions". Optional `--erase-on-evict` (default off) issues
   `POST /slots/{id}?action=erase` for determinism (guards against upstream
   `--cache-idle-slots` restore bugs #27148/#30961).
9. **Platforms:** macOS arm64 (Apple clang ≥16, developed on clang 21 + MacPorts
   CMake/ninja) and Ubuntu 24.04 (g++ ≥13). Strict C++20 only — no C++23
   (`std::expected`, `std::print`), no compiler extensions, libc++ and libstdc++ both green.
10. **Configuration:** command-line only. Designed so a JSON config file can be
    added later: all settings funnel into a single plain-data `util::Options`
    aggregate; the CLI parser is the only writer in v1.
11. **Console status:** rich enough to run llmp without a dashboard — periodic
    status line (`--status-interval`, default 10 s) showing per-backend health,
    active/slots, approximate tokens/sec per live connection, queue depth,
    binding count; plus event lines (backend up/down, request completions, queue
    timeouts). t/s figures are approximations (SSE-event-rate window; prefers
    llama.cpp's `timings.predicted_per_second` when present).
12. **Status architecture (MVC, dashboard-ready):** all status flows through the
    `status` module event bus — Model (`StatusModel`) built from `StatusEvent`s;
    views (console, `--log-json` JSONL stream, `/stats` renderer) render on their
    own thread. A future interactive dashboard / menu-bar app is just another
    View (in-process or fed by the JSONL stream + `/stats` polling); the event
    schema is additive-only.
13. **Backend health:** failure-driven + polling state machine (Unknown/Healthy/
    Unhealthy). Unhealthy backends are excluded from routing **immediately**
    (probe failure or request-path connect failure); offline backends are
    re-probed every `--offline-probe-interval` (default 60 s, vs 15 s healthy
    cadence); on death their affinity bindings are evicted (KV cache is gone) and
    warm-reservation cleared; recovery rejoins automatically as a cold backend.
14. **Concurrency contract (llmp-spec §4.4):** explicit thread inventory with
    shutdown join order; lock inventory L1–L5 with the single legal nesting
    L3(core)→L4(status) and everything else leaf-locked; one condition variable
    with predicate waits in ≤ 250 ms slices (stop-flag re-check); `noexcept`
    lease release; atomics whitelist (stop flag + per-request cancel);
    snapshot-must-pull-gauges-before-locking rule (closes an AB-BA deadlock
    found during design review); TSan CI preset + `DEBUG_LOCK_ORDER` asserts.
    New locks/threads require amending the contract first.
15. **Inter-module communication matrix (llmp-spec §5.5):** every cross-module
    channel enumerated (C1–C21: callbacks, direct API calls, events, the
    core→app→llamacpp `EvictSink`, gauge pulls). A design review pass found and
    fixed: lost evict notices from the backend-death path (now a single sink for
    both producers), missing retry-exclusion API (`RouteRequest::exclude`),
    un-wired `ModelRegistry` in `HealthPoller`, missing console events
    (`EvQueueTimeout`, `EvAlert`), ambiguous `RequestRecord` ownership (now
    status-owned), and unspecified `EvQueue` emission responsibility (Router).
    New channels require amending the matrix.
16. **Fresh-eyes spec review (adversarial subagent, zero context) →
    PASS-WITH-FIXES, all fixes applied:** canonicalization made deterministic
    and contradiction-free (§6.1: blacklist semantics, parse-order keys,
    `tool_calls`/`tool_call_id` included, pinned join delimiters, 400 on
    undigestible bodies); motivating-example step 8 now recomputes (warm_since
    refresh at lease release + fewer-active tie-break, choreography pinned);
    master §5.2 sketches reconciled to module headers (+ authoritativeness
    rule); proxy→llamacpp dep added to the graph; lock inventory extended
    (L6/L7) and AffinityIndex declared to share L3; relay invariant restated
    (content preserved, framing is llmp's) with Sink CL/HEAD semantics and
    `probe_hangup()`; `--no-backend-header`, `--client-idle-timeout`,
    `--connect-timeout` added; fractional durations; JSONL stream identity =
    stderr; bound-waiters-own-their-releases queueing; queued-client hangup
    detection; DNS/IPv6/fd-budget/version/cors/rotation pinned; test hygiene
    (LLMP_TEST_SLACK, no disjunctive assertions, erase debounce on injected
    clock).

17. **Cross-variant convergence batch (dual-variant fresh-eyes audit,
    2026-11-01; applied identically to the `llmp-poll` spec set):**
    (a) **Scale revised** — initially 1 operator; target ~20 users, up to
    ~10 backends, worst-case concurrent streams in the low hundreds; 1000s of
    connections is a v2 driver, not a v1 goal (§1).
    (b) **Health-probe isolation** — new `--probe-timeout` (default 5 s)
    bounds the ENTIRE probe transaction (connect + head + body) per probe on
    dedicated (non-pooled) connections; fixes the HealthPoller head-of-line
    stall where one TCP-accepting-but-wedged backend starved every other
    backend's probes for up to the 600 s non-stream read timeout. 600 s
    remains ONLY the non-stream REQUEST read timeout (§8, llamacpp §2).
    (c) **Ticket-first admission kernel** — Router becomes non-blocking-first:
    `try_acquire` → `Lease | TicketId | Reject`, `cancel_ticket`/`expire_ticket`
    seams, `AdmitFn` completion firing exactly once per ticket and NEVER
    under L3 (collected per admission pass, fired after L3 release); the
    blocking `acquire()` is demoted to a thin wrapper over the same kernel
    (threaded build only; proxy unchanged). One queue implementation and one
    SHARED ticket-kernel test suite across both variants (§5.2, §7.2, §4.4,
    core.md). Supersedes parts of #14's single-condvar wait narrative and
    fixes the "QueueTimeout at exact fake time" untestability.
    (d) **Queued-idle rule** — `--client-idle-timeout` is SUSPENDED while a
    request is queue-waiting; only `--queue-timeout`, the hangup probe, and
    shutdown bound the wait (§7.2, §8).
    (e) **Stall observability** — `/stats` per-backend `oldest_lease_age_s` +
    totals `queued_oldest_age_s` (pure gauge fields; the pinned field list is
    now shared across variants) (§5.3).
    (f) **Shared-seam manifest** — sources byte-shared with the future poll
    variant enumerated in 00-infra (json, util, status event-schema headers,
    core post-ticket-first, plus a new pure `http/framing.hpp` codec);
    `EvAlert` code list gains `probe_iteration_overrun` (enum shared;
    poll-only producer codes noted in §5.4).
18. **Re-audit repair batch (fresh-eyes pass over the repair batch itself,
    2026-11-01; findings H1–H3 / M4–M11 / L1–L12, all applied):**
    `Reject::BoundFull` added — `--bound-full-policy reject` is now
    representable as the third legal at-enqueue outcome (§5.2, §7.2, core.md,
    proxy.md); Router gains `begin_shutdown()` + a `ResolutionSink` ctor
    param (shared surface with the poll kernel, core.md §1); `CancelFn`
    declared in core.md's frozen header (threaded-only); retry set completed
    to include `RecvEof`/`RecvTimeout`-before-head and `ConnectDns` (§7.3
    parity); framing.hpp gains `parse_status_line` (poll reuses, no parallel
    parser); llamacpp §3's pool contradiction deleted (control plane never
    pools); hangup-probe rate cap mirrored into §7.2; stale L1–L5 reference
    → L1–L8; shared-suite sentence completed with the behavioral-contract
    clause (00-infra §1.1); undeclared `all_backends_recovered` code name
    removed.
19. **Pre-build amendment batch (2026-11-01):**
    (a) **Session-header override REMOVED** — identity is prefix-digest only
    (§6.4 rewritten as "no client-supplied identity"; `--session-header` flag
    and `Options.session_header` deleted; `SessionKey` loses its `Source`
    enum; `EvSessionBound` reasons now `prefix|load|spill`). Rationale:
    OpenCode can only send static per-provider headers — a shared constant
    would collapse all conversations into one pinned session, silently
    defeating load balancing. The outbound `X-LLMP-Session` debug header
    toward backends stays. Supersedes #3's override clause.
    (b) **Repo:** fresh `git init` at M0; **MIT** license; frozen spec
    snapshot vendored to `docs/spec/` (binding for module agents).
    (c) **Ubuntu best-effort** until a Linux host exists — local macOS
    `scripts/ci.sh` is CI; gcc/docker paths kept plumbable, non-gating.
    (d) **Console:** no ANSI unless `isatty`; goldens plain byte streams.
    (e) **llama.cpp ref** pinned in `docs/spec/llama-ref.txt`, refreshed
    periodically by re-running adapter fixtures.
    (f) **OpenCode fixture capture starts day one** (feeds M1 canonical
    goldens). (g) **Accepted risks named:** body-buffer worst case
    (`--max-clients` × `--max-body-bytes`); the API key (`$LLMP_API_KEY`) is not a security
    boundary; remote use via **SSH tunnel only** (which is why no TLS).
    (h) Non-gating `test_smoke_bench` at M5.

## Motivating Example (acceptance scenario)

Topology: `jaguar` (slots=2, speed=2.0), `taddy-1` (slots=1), `taddy-2` (slots=1).

1. Agent A → jaguar (fastest free).
2. Agent B → taddy-1 (jaguar degraded by A's active request and warm for A).
3. A finishes; jaguar now idle but **reserved** for A (cache-reserve window).
4. Agent C (new) → taddy-2 (jaguar penalized: reserved for A's warm cache).
5. Agent D (new): taddies full → D → jaguar (only option; shares with A's warm cache).
6. B and C finish.
7. B → taddy-1 (binding within TTL).
8. Agent E → **taddy-2**: jaguar still runs D (2.0/2 = 1.0, warm for D → 0.25);
   taddy-2 free, warm for C (→0.25); tie breaks on **fewer active** → taddy-2.
   (C's binding expires on TTL separately; if D had finished first, E would get
   jaguar — §7.1's trace and the integration test pin both variants.)

This scenario is codified as an integration test against `mockllama`
(see [modules/app-integration.md](modules/app-integration.md)).

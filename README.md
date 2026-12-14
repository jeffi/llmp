# llmp

Zero-dependency LLM proxy / gateway / load-balancer for heterogeneous
llama.cpp `llama-server` backends, with KV-cache-aware (prompt-prefix
affinity) routing. C++20, hand-written HTTP/JSON/CLI — no runtime
dependencies. MIT licensed.

**Status: v1 (M5).** All unit + integration suites (incl. the motivating
topology scenario) gate in CI against `mockllama`; real-hardware conformance
and the OpenCode smoke are manual release rituals (`scripts/` +
`docs/acceptance-template.md`).

## What & why

llmp sits between agents (OpenCode and similar OpenAI-API clients) and a set
of `llama-server` instances, exposing one OpenAI-compatible endpoint. Its
core value over general-purpose gateways is routing that understands llama.cpp
prompt caching: a conversation's KV cache lives on whichever backend served
it, so follow-up turns are only fast if they go **back** to that backend. llmp
derives a session identity from a digest of the request prefix (sampling-param
changes don't break it; message/tool changes do), binds sessions to backends,
never exceeds a backend's `-np N` slot count, and places new conversations by
speed weight (`speed / (active + 1)`) with a warm-cache penalty that keeps a
busy-but-warm server from stealing traffic it can no longer serve quickly.

The motivating problem (`llmp-spec.md` §7.1): one **jaguar** box
(speed 2.0, 2 slots) and two **taddy** boxes (speed 1.0, 1 slot each), many
agent conversations. Round-robin re-prefills everything; naive stickiness
overloads jaguar. Affinity-aware placement gets both: jaguar wins idle new
conversations, warm penalties push new work to idle taddies while jaguar's
cache is reserved for its conversation, saturated backends queue their own
sessions instead of scattering them — see [How affinity works](#how-affinity-works).

## Build

Requirements: a C++20 toolchain (Apple clang or GCC ≥ 13), CMake ≥ 3.25,
ninja. No runtime dependencies; no network at build time.

```sh
scripts/ci.sh                  # the gating run: mac-debug-asan + ctest + gcc portability sweep
scripts/ci.sh --tsan           # + TSan on the concurrency-labeled suites
scripts/ci.sh --docker         # best-effort Ubuntu gcc path in ubuntu:24.04 (non-gating)

# or manually, per preset (mac-debug, mac-debug-asan, mac-tsan, mac-release,
# ubuntu-gcc-debug-asan, ubuntu-gcc-tsan, ubuntu-gcc-release):
cmake --preset mac-release
cmake --build --preset mac-release --parallel
ctest --test-dir build/mac-release --output-on-failure
```

## Quickstart

```sh
# 1. one llama.cpp backend (add --slots so /slots introspection works)
llama-server -m models/Qwen3-4B-Q4_K_M.gguf --port 18001 -np 2 --slots &

# 2. one llmp in front of it
./build/mac-release/llmp --backend jaguar=http://127.0.0.1:18001,slots=2,speed=2.0

# 3. watch it (no install: the page is compiled into the binary)
open http://127.0.0.1:8108/ui

# 4. ask it (add "stream": true for SSE — relayed flush-per-chunk)
curl -N http://127.0.0.1:8108/v1/chat/completions \
  -H 'Content-Type: application/json' \
  -d '{"model":"qwen3-4b","messages":[{"role":"user","content":"ping"}],"stream":true}'
```

Endpoints: `POST /v1/chat/completions`, `POST /v1/completions`,
`GET /v1/models`, `GET /health`, `GET /stats` (+ `GET /stats/stream`, and the
dashboard at `/ui`). The response header
`X-LLMP-Backend` names the backend that served the request
(`--no-backend-header` opts out). For a three-instance test topology on one
machine see [`scripts/topology-llama.sh`](scripts/topology-llama.sh); for
OpenCode end-to-end acceptance, [`scripts/smoke-opencode.sh`](scripts/smoke-opencode.sh).

## Dashboard

Open **<http://127.0.0.1:8108/ui>** — `/` redirects there. Running llmp is
running the monitor: the page, its stylesheet and its script are compiled into
the binary and served from the same port as the API, so there is nothing to
install, no static directory, no node_modules, and no second process to keep
alive. Remote? The same ssh tunnel that carries the API carries the page:

```sh
ssh -L 8108:localhost:8108 host   # then browse http://127.0.0.1:8108/ui
```

What it shows: per-backend slot bars (one cell per KV slot, htop-style) and the
**KV line** — how much context the backend is actually *holding*
(`cache 233k tok resident · 3 of 4 slots warm · 22% of 1.05M`), because "3/8
busy" hides the thing that matters: a backend full of idle warm sessions is why
the next request is fast and why you should not restart it. The numbers come from
llama-server's `/slots` (`--ui-slots`, on by default), dated and explained when
they are not fresh. Read the line as *holding*, never as *doing*: on the Strata
builds `/slots` is a wrapper-side **event view** — its counts move at
admission, park and erase, never mid-decode, and a request running alone never
occupies a batch slot at all (the engine's solo path; source-read 2026-12-10) —
so the per-slot columns that used to live there were retired: they printed
confident `idle`s over zeros the engine had never touched. What two
consecutive reads honestly establish prints as event counts (`2 parked`,
`released 1 slot · 6.1k tok`; erases llmp itself ordered stay quiet). The
box-level KV-swap news is the conversation cache's movement —
`+2 parks +1 evicts since last read`, on the scoreboard line, amber on
eviction, and still printed with `--no-ui-slots` because it is a `/metrics`
quantity. Live activity is what
llmp's leases and the **backend's scoreboard line** (`backend generating`,
`--ui-backend-metrics`) assert. The polling feeds
`/stats`, not just the page, so it keeps running under `--no-ui` — `--no-ui-slots`
is the flag that stops the backend traffic. Plus: in-flight
and fleet tok/s graphs, the requests in flight with their live token counts,
recently completed requests (ttft, duration, abort and upstream flags), the
session→backend affinity table, and the status event log with its resume cursor.
Keys: `p` pause, `g` graphs, `e` clear events, `1`–`4` graph window, `?` help.
It follows the OS light/dark theme.

Under each backend, two lines are the backend speaking for itself. The
**fingerprint** line is what it says it *is* — build, model, and the slots the
process started with — read once from `/props` at first health and again on every
recovery, and when the slot count disagrees with the config the whole page
counts against, both numbers sit on the line unhighlighted (`config slots=2 ·
backend 4`) — capping concurrency below the process's slots is often a choice,
not a mistake. The **scoreboard** line is what it
says it is *doing*: `backend generating · 1 queued · 38.9 tok/s (backend) ·
backend reuses 92.7% of prompt`, polled from `/metrics` at a slow cadence and
**off until you ask** (`--ui-backend-metrics`) — the document is a vendor
extension rather than a llama.cpp one, and every poll costs that backend a fresh
connection and ~15 KB. What the bill buys is a fact no slot endpoint can give:
a box whose entire slot view says `idle` while it decodes will say
`generating` here — the page's only live-activity claim about the backend
itself, at the granularity where these engines actually report it. The reuse ratio is the
backend's own since-start KV reuse, printed beside (never merged with) llmp's
per-request `cache` figure, because they measure different things.

At `--tune=measured` a third line appears under each backend — the tuner talking
about itself — and one strip under the whole fleet. The backend line is the belief
in operator words: `believes 46.1–53.8 tok/s (reliable) · curve 1.00/k0.35 · 9
samples (7 live · 2 probe · 0 scoreboard) · rejected 12 too short, 1 unattributed`,
then one bar per concurrency bin (solid = hot enough that placement uses it
verbatim, faded = still priced from the belief; hover says samples and the average
request length that produced it). The range is what `μ±σ` MEANS and the word is the
same gate placement consults, so the page and the router can never disagree about
trust; the `rejected` part in amber is the more useful half of the line, because
"knows nothing because the traffic is too short to measure" is a different
situation from "knows nothing". The fleet strip is the tuner's scoreboard on itself:
where placement's rates came from (`162 · 91 measured · 66 belief · 5 prior`), how
often it would have chosen a different box than the operator's `speed=` hints or
than plain round-robin, how many of its beliefs are currently reliable, and how
honest those beliefs' own error bars turned out to be (`-3% bias · 1.1 σ²` — a
spread checked against the error it actually made, not a claim of certainty). The
last figure is `tok/s quoted`: what the same completed requests would have cost a
hint-driven or round-robin policy, priced by the very scores that decided — so it
is a **quote, not a bill**, and it inherits the tuner's own beliefs. That is why
the two numbers that need no belief to mean something (the disagreement count and
the calibration) sit beside it rather than under it. None of this exists below
`measured`: the audit rides the tier, not the dashboard.

It reads the same two endpoints you can read by hand — push over SSE, falling
back to polling `/stats` if the stream is unavailable (`--no-ui`, or a proxy in
between that buffers):

```sh
curl -N localhost:8108/stats/stream      # snapshot / tick / event frames, plain SSE
curl -s 'localhost:8108/stats?since=0'   # the same document, one shot, with catch-up
```

**The page holds a read credential, not your API key.** If an API key is
configured, llmp mints a separate dashboard token at startup (printed once, at
Info) and hands the page that instead; the key never reaches the browser, so a
tab looking at the monitor cannot spend inference. The token opens `/stats` and
`/stats/stream` only — `/v1/*` still demands the key. Pin the value with
`$LLMP_UI_TOKEN` if you would rather not read it out of the log. With no API key
configured, `/stats` stays unauthenticated exactly as it has been since v0.1.

The page is three files with no framework, no build step and no third-party
script (`src/ui/`), and it is served with `Content-Security-Policy: default-src
'none'; script-src 'self'; style-src 'self'` — which is only credible because
there is no inline script anywhere and nothing cross-origin to fetch.

## CLI reference

Generated verbatim from `llmp --help` (output as of v0.5; regenerate with
`llmp --help` and paste — this block is documentation, not a duplicate of argparse).

```
usage: ./build/mac-release/llmp [options]

All SEC arguments accept fractional seconds: "120", "0.2", "1.5s", "5m", "inf".

Secrets / environment: the API key can come from $LLMP_API_KEY instead of the
command line — a key passed as a flag is visible to any local user via `ps`.
Precedence: defaults < environment < flags (both $LLMP_API_KEY and --api-key
add to the accepted-key set; neither set = open proxy). More options may adopt
the LLMP_<FLAG> environment form later.

Backends (at least one required):
  --backend NAME=URL[,slots=N][,speed=F][,model=M][,class=S]   repeatable
      URL: http://host[:port][/prefix]  (omitted port -> 80; commas inside URLs
      must be %-encoded)
      class=S: measured-tier pooling tag (§7.1) — backends with the same class
      share the fitted concurrency curve, and a class sibling's trusted level
      centers a newcomer's prior; informational at every lower tier
      example: --backend jaguar=http://127.0.0.1:18001,slots=2,speed=2.0

Server:
  --host HOST                     default 127.0.0.1 (IPv6 literal / :: ok)
  --port N                        default 8108
  --max-clients N                 default 128
  --api-key KEY                   DEPRECATED (visible in `ps`); repeatable.
                                  Prefer $LLMP_API_KEY. Neither = open proxy
  --client-idle-timeout SEC       default 3600

Routing / affinity:
  --queue-timeout SEC|inf         default 120
  --bound-full-policy wait|spill|reject     default wait
  --cache-reserve SEC             default 600   (0 disables reservation)
  --session-ttl SEC               default 1800
  --max-bindings N                default 1024
  --prefix-block N                default 1024 bytes
  --warm-penalty F                default 0.25
  --no-warm-penalty
  --retries N                     default 2 total attempts (>= 1)

llama.cpp integration:
  --health-interval SEC           default 15 (poll Healthy backends); 0 disables
  --offline-probe-interval SEC    default 60 (re-probe Unhealthy backends)
  --probe-timeout SEC             default 5 (entire probe transaction)
  --idle-conn-reap SEC            default 120
  --connect-timeout SEC           default 5 (DNS included)
  --erase-on-evict                default off
  --tick-interval SEC             default 1

Limits / logging / status:
  --max-body-bytes N              default 64MiB
  --log-level error|warn|info|debug|trace     default info
  --log-file PATH                 default stderr; append mode; NO rotation
  --log-json                      stderr becomes the JSONL event stream
  --status-interval SEC           default 10; 0 disables
  --no-request-log                suppress per-request "done" console lines
  --no-backend-header             omit X-LLMP-Backend response header

Self-tuning (M6):
  --tune off|observe|speed|load|cache|measured
                                  default off = perf pipeline fully unwired
                                  (routing and /stats identical to v0.1.1);
                                  observe = collect stats, route unchanged;
                                  speed = placement uses measured tps@1 where
                                  hot (falls back to the speed= hint cold);
                                  load = placement predicts completion time
                                  (tps@k_after, prefill of uncached bytes,
                                  queue wait) and scores throughput (§7.1);
                                  cache = load + measured arithmetic replaces
                                  the binary warm penalty where it can price
                                  the stay-warm vs move trade (§7.1);
                                  measured = cache + a Kalman posterior over
                                  each backend's solo rate fills cold bins,
                                  idle-time probing keeps it fresh, and a
                                  sustained margin can move a bound session
                                  (§7.1 measured tier, decision #39)
  --tune-min-samples N            default 20; hot gate: samples in a stat bin
                                  before a measurement outranks its hint
  --tune-half-life SEC            default 600; EWMA half-life of the estimates
  --state-file PATH               persist perf stats across restarts (requires
                                  --tune=observe+); unset = OFF (no file I/O)
  --persist-bindings              also persist affinity bindings in the state
                                  file (requires --state-file); reload is
                                  best-effort — a llama restart voids KV, and
                                  one stale binding only mis-routes one request
  --state-save-interval SEC       default 60 (final write always happens
                                  during shutdown drain); 0 = shutdown only
  --stat-ttl SEC                  default 604800 (7 d); loaded samples older
                                  than this are ignored

Measured tier (M7 — only consulted at --tune=measured):
  --probe-interval SEC            default 300; cadence of the idle-time decode
                                  probes that keep the posterior fresh (§7.1);
                                  inf disables probing entirely (floor 5 — a
                                  probe is a real decode on a real box)
  --probe-tokens N                default 32; decode length of one synthetic
                                  probe (prices the decode phase, stays short —
                                  the probe connection's cap is --probe-timeout)
  --migrate-margin F              default 1.25; sustained score factor an
                                  alternative must show before a BOUND session
                                  is moved off its backend; 0 or <= 1 disables
                                  the migration veto (§7.1 migration note)
  --migrate-dwell SEC             default 45; how long the margin must persist
                                  (per session witness) before the veto fires
  --migrate-cooldown SEC          default 600; minimum gap between two
                                  migrations of the same session

Dashboard (browser status page + JSON/SSE stats):
  --no-ui                         serve no dashboard: /ui and /stats/stream
                                  answer 404. GET /stats exists either way, and
                                  so does --ui-slots polling: it feeds that
                                  document, not just the page
  --ui-token TOKEN                credential for /stats and /stats/stream (a
                                  separate, read-only credential: the API key is
                                  NEVER sent to a browser, and the page cannot
                                  perform any mutation). $LLMP_UI_TOKEN is the
                                  `ps`-invisible form; unset = a random token is
                                  minted at startup and logged once. The page is
                                  handed it automatically, which means anyone who
                                  can reach the listen port can READ stats
                                  (default bind 127.0.0.1; remote use is
                                  ssh-tunnel-only, §2)
  --ui-interval SEC               default 1; stream tick cadence
  --ui-max-streams N              default 4 concurrent streams; each holds one
                                  worker thread (counts against --max-clients)
  --ui-stream-max-age SEC         default 3600; the page reconnects on close, so
                                  a half-open tab cannot hold a thread forever;
                                  inf = never close on age
  --ui-slots                      poll llama-server /slots for the per-slot KV
                                  panel (on by default; needs llama-server run
                                  with slot reporting — one that answers 501 is
                                  asked once, ever, and reported "unsupported")
  --no-ui-slots                   do not poll /slots at all — this, not --no-ui,
                                  is the flag that stops that backend traffic
  --ui-slots-interval SEC         default 2 (own cadence on the health-poller
                                  thread, healthy backends only, each read
                                  bounded by --probe-timeout)
  --ui-backend-metrics            poll the backend's vendor /metrics for the
                                  scoreboard line (OFF by default): the
                                  document is NOT llama.cpp-standard (stock
                                  builds 404 or answer Prometheus text — both
                                  are noted once, ever), and each poll costs
                                  one fresh connection and ~15 KB to the
                                  backend. What it buys is what no llama.cpp
                                  endpoint says: liveness at backend
                                  granularity, the backend's own queue depth,
                                  and its KV-reuse ratio
  --no-ui-backend-metrics         the default, stated explicitly
  --ui-backend-metrics-interval S default 10 (same poller thread and rules as
                                  --ui-slots; a slower cadence is the point)
  -h, --help                      show this help
  -V, --version                   show version
```

Notes on the non-obvious parts:

- **Seconds arguments** accept `"120"`, `"0.2"`, `"1.5s"`, `"5m"`, and `"inf"`
  (where sensible: `--queue-timeout inf` waits forever until shutdown,
  hangup, or all-backends-down).
- **`--backend` grammar:** `NAME=http://host[:port][/prefix]` — omitted port
  means 80; a path prefix is prepended to forwarded paths (handy behind
  path-routing tunnels); commas inside a URL must be %-encoded; `https://` is
  rejected. `slots` defaults to 1, `speed` to 1.0.
- **API key** — supply it via the **`$LLMP_API_KEY`** environment variable, not
  `--api-key`. A key on the command line is visible to every local user in
  `ps`; an env var is not (on Linux it is only readable via `/proc/<pid>/environ`
  by the same user or root). `--api-key` still works but is **deprecated** (it
  prints a one-time warning) and remains available for repeatable multi-key
  setups; `$LLMP_API_KEY` and `--api-key` both add to the accepted set. The key
  is checked as `Authorization: Bearer` on `/v1/*`; `/stats` and `/stats/stream`
  also accept the dashboard token (see **Dashboard** above), and `/health`, `/`
  and the dashboard assets need nothing. It is a convenience gate, **not** a
  security boundary — remote access is SSH-tunnel-only (see below).
- **`--health-interval 0`** disables probing entirely: backends start Healthy
  ("trust mode"). `--cache-reserve 0` disables the warm-cache reservation
  window.
- **`--log-json`** replaces the human console lines on stderr with a JSONL
  event stream (the schema is the stable dashboard contract, spec §5.4);
  `--log-file` keeps logging in append mode regardless (no rotation). At
  `--tune=measured` that stream is also the durable tuning audit: every priced
  `start` record carries a `tune` object saying why its box won and what the
  naive policies' boxes would have been worth. An admit the tier billed without
  contesting — the session's binding held — carries the kept box's price and a
  `keep` flag, and nothing else: no runner-up, no baseline, because a keep
  compared nothing. That flag is what puts a caching fleet's majority traffic in
  the audit instead of only its minority of choices. The tuner's own actions
  arrive as `probe` / `trust` / `migrate` / `fit` records. Both exist at that
  tier and nowhere else. **`scripts/tune-check.py <that file>`** reads it back
  and answers "did the tuner's belief match the box?" — per backend, per what
  sourced the rate, per whether the admit was chosen or kept, and over time. Note
  the units it is careful about:
  `tune.price` is the predicted rate of the whole TURN (prefill of the uncached
  prompt included), while `done.tps` is the backend's DECODE rate, so a raw
  `tps`/`price` ratio above 1 on a fleet that prefills is arithmetic, not
  optimism. Neither is the score's `--warm-penalty` multiplier: while a box holds
  another session's cache inside `--cache-reserve` its score is ×0.25, and on a box
  with more slots than the fleet has sessions that is nearly every request — so the
  tool rebuilds that factor from the log's own placements and divides it out before
  reporting a bias (it prints the share of rows it did, and `--warm-penalty 1` leaves
  it in). Neither is `tokens_est`, the deployment-wide generated-length EWMA the score
  divides by: it is never stamped, so the tool replays perf's own Ewma — time-weighted
  on a 600 s half-life, seeded by the first sample, the constant 128 until 20 samples
  land, fed by every completion *and every probe* — instead of averaging recent
  completions, which is a different number on any fleet whose traffic is not uniform
  (a proxy that booted cold priced its first twenty requests with 128 while a
  recent-completions mean quoted 250, and `/stats`'s `perf.gen_tokens` is the tier's
  own answer, so the replay can be checked against the binary rather than against
  prose). Neither is the k a table is grouped by: placement prices a box at the
  occupancy of the request being admitted, while the model files that request's
  completion under the mean of its occupancy at admit and release, so a bin and an
  admit count are different populations — which is why the tool prints both
  groupings, marks each admit-k row with the share of its rows that really landed in
  that bin, and calls only a ratio that survives both a finding about the fitted
  curve. What remains is the belief as the bound the log actually supports, with the
  inference-free checks kept beside it. A failed `probe` says why in
  the noun that matters:
  llmp finds out which generation surface a build answers (`/completion`,
  `/v1/completions`, or the chat route) and remembers it, and a build with
  none answers once and is then left alone rather than asked again every
  `--probe-interval`.
- **Exit codes:** 0 clean shutdown, 2 usage/config error, 3 listen failure.
  `SIGINT`/`SIGTERM` drain gracefully: accept stops, queued waiters get 503,
  in-flight requests finish within a 30 s grace.

## `/stats` field guide

`GET /stats` renders the full observability snapshot (pinned field list,
spec §5.3; asserted by `test_render_stats`). Example — jaguar busy with one
conversation, one taddy serving, one idle:

```json
{
  "schema": 1,
  "t": 4212.6, "wall_t": 1762285002.9,
  "meta": {
    "version": "0.5.7", "build": "Release", "listen": "127.0.0.1:8108",
    "tune": "off", "uptime_s": 4212.6, "ui": true, "ui_slots": true,
    "ui_interval_s": 1.0, "ui_slots_interval_s": 2.0,
    "ui_backend_metrics": true, "ui_backend_metrics_interval_s": 10.0,
    "cost": { "usd_per_m_prompt": 1.5, "usd_per_m_completion": 5.0,
      "usd_per_m_cache_read": 0.15,
      "basis": "mid-tier hosted API, Dec 2026 ($1.50/M prompt, $0.15/M cache read, $5.00/M completion)" }
  },
  "backends": [
    {
      "name": "jaguar", "url": "http://127.0.0.1:18001",
      "slots": 2, "active": 1, "queued": 1, "healthy": true,
      "warm_holder": "p3f7d9a1c55e02b8", "last_error": "", "down_since": 0,
      "tps_now": 38.4, "tok_per_s_ewma": 36.1,
      "tps_smooth": 34.9, "tps_15s": 36.0, "tps_1m": 21.4, "tps_5m": 6.9, "tps_15m": 2.8,
      "tps_peak": 44, "erase_count": 0, "oldest_lease_age_s": 4.2,
      "slots_state": "ok", "slots_age_s": 0.4, "slots_note": "",
      "slots_detail": [
        { "id": 0, "state": "processing", "n_ctx": 8192, "n_prompt": 2110,
          "n_cache": 2391, "n_predict": 128, "cache_prompt": true },
        { "id": 1, "state": "idle", "n_ctx": 8192, "n_prompt": 0,
          "n_cache": 6104, "n_predict": 0, "cache_prompt": true }
      ],
      "props_state": "ok", "props_age_s": 1240.6, "props_note": "",
      "props": { "build_info": "Strata 0.1.69", "model_alias": "qwen3-4b",
        "total_slots": 4, "n_ctx": 262144, "vision": true, "sleeping": false },
      "metrics_state": "ok", "metrics_age_s": 3.4, "metrics_note": "",
      "metrics": { "live_state": "generating", "live_queued": 0, "live_running": 1,
        "live_waiting": 0, "live_admitting": 0, "live_outside_slots": 1,
        "live_tok_s": 38.9, "requests": 3127, "prompt_tokens": 416191488,
        "reused": 385970102, "output_tokens": 2953053, "prompt_ms": 7638562.5,
        "decode_ms": 78594707.7, "conv_requests_reused": 485,
        "conv_reused_tokens": 385970102, "conv_parks": 446, "conv_restores": 86,
        "conv_evictions": 207, "conv_bytes": 4141546640, "conv_budget_mib": 8192 },
      "totals": { "requests": 431, "requests_timed": 429, "tokens_in": 1180400,
        "tokens_out": 96120, "tokens_cached": 1092300, "cache_hit": 0.9254,
        "head_avg_s": 0.34, "usd_priced": 0.7766, "peak_active": 2 }
    },
    {
      "name": "taddy-1", "url": "http://127.0.0.1:18002",
      "slots": 1, "active": 0, "queued": 0, "healthy": true,
      "warm_holder": "p9c02e4a77b1d6f5", "last_error": "", "down_since": 0,
      "tps_now": 0, "tok_per_s_ewma": 17.9,
      "tps_smooth": 0, "tps_15s": 0, "tps_1m": 0, "tps_5m": 0, "tps_15m": 0, "tps_peak": 26,
      "erase_count": 0, "oldest_lease_age_s": 0,
      "metrics_state": "unsupported", "metrics_age_s": -1,
      "metrics_note": "metrics endpoint answers Prometheus text, not JSON",
      "totals": { "requests": 512, "requests_timed": 512, "tokens_in": 2019400,
        "tokens_out": 210380, "tokens_cached": 1888100, "cache_hit": 0.935,
        "head_avg_s": 0.29, "usd_priced": 1.5321, "peak_active": 1 }
    }
  ],
  "bindings": 3, "queue_depth": 1, "requests_in_flight": 1,
  "clients_active": 12, "queued_oldest_age_s": 2.5,
  "fleet": {
    "tps_now": 38.4, "tps_smooth": 34.9, "tps_15s": 36.0, "tps_1m": 21.4,
    "tps_5m": 6.9, "tps_15m": 2.8, "tps_peak": 52,
    "totals": { "requests": 943, "requests_timed": 941, "tokens_in": 3199800,
      "tokens_out": 306500, "tokens_cached": 2980400, "cache_hit": 0.9314,
      "head_avg_s": 0.313, "usd_priced": 2.3087, "peak_active": 3 }
  },
  "bindings_view": [
    { "session": "p3f7d9a1c55e02b8", "backend": "jaguar",
      "depth": 6, "last_seen": 4211.1 }
  ],
  "live": [
    { "session": "p1a4be93", "backend": "jaguar", "kind": "chat", "stream": true,
      "t_start": 4208.4, "t_last": 4211.0, "tokens": 41, "est_tps": 38.4,
      "req_bytes": 21374 }
  ],
  "recent": [
    { "t_start": 4200.1, "t_head": 4200.34,
      "t_first_token": 4200.9, "t_end": 4202.7,
      "session": "p9c02e4a77b1d6f5", "backend": "taddy-1",
      "req_bytes": 21374, "resp_bytes": 4021, "sse_events": 96,
      "status": 200, "client_aborted": false, "upstream_failed": false,
      "retried": false, "tps": 18.2 }
  ],
  "events": [
    { "seq": 118, "t": 4208.4, "ev": "start", "session": "p1a4be93",
      "backend": "jaguar", "kind": "chat", "stream": true, "req_bytes": 21374 }
  ],
  "capabilities": []
}
```

`events[]` appears only with `?since=` (or on the stream's snapshot frame); the
`live` row's `est_tps` is what the `tps_now` column on its backend sums up — and
`tps_now` is the only tokens/s on this page built that way, which is why it is not
the headline (see "Load and the ledger" below).

**Timestamps are uptime, not wall time.** Every stamp in the document — `t`,
`recent[].t_*`, `live[].t_start`, `events[].t`, `bindings_view[].last_seen` — is
seconds since llmp started, so ages are `t - ts` against a clock that cannot jump
because someone set the system time. `wall_t` says what `t` was in Unix epoch
seconds, which is what lets a reader that is not this process (a browser) render
"4 minutes ago" and keep aging rows between documents.

**Additive fields (v0.3 and v0.4)** — the fields above keep their names and
positions, which is why `schema` stays at `1`:

| field | meaning |
|---|---|
| `schema` | document version, `1`. Additive fields never bump it; a bump means a reader must change. |
| `t` / `wall_t` | the instant this document was built, in the two units above. |
| `meta` | `{version, build, listen, tune, uptime_s, ui, ui_slots, ui_interval_s, ui_slots_interval_s, ui_backend_metrics, ui_backend_metrics_interval_s}` — what is running, and how often the volatile parts refresh (the stream's tick, the KV poll's cadence and the scoreboard's are separate numbers because they are separate flags), and whether the scoreboard was ever asked for |
| `live` | requests in flight right now: `{session, backend, kind, stream, t_start, t_last, tokens, est_tps, req_bytes}` (`t_last` is the most recent progress event, so a stalled stream is visible as age-without-tokens). |
| `events` | the catch-up ring (`{seq, t, ev, …}`, oldest first) — present only when asked: `?since=<seq>`, or the stream's snapshot frame. `seq` restarts at 1 when the process does, so a cursor from a previous run is treated as no cursor at all rather than freezing a reader that waits for events it already has. |
| `fleet` | the fleet's own load windows and since-start ledger: `{tps_now, tps_smooth, tps_1m, tps_5m, tps_15m, tps_peak, totals}` (below). Ships on `tick` frames too, so a streaming reader gets a smoothed rate without a second request. |
| `capabilities` | mutations this build accepts. **Empty**: the dashboard reads and nothing else. Published so a future UI can discover what it may offer instead of inferring it from a version number. |

Query parameters, both optional and both **ignored rather than rejected** —
`/stats` is a surface people type into by hand, so a typo in a query must not
cost them the data they came for:

- `?since=<seq>` — include `events[]` for everything after that delivery seq.
- `?view=core` — the volatile subset only (`t`, `wall_t`, `backends`, `live`,
  `bindings`, `queue_depth`, `requests_in_flight`, `clients_active`,
  `queued_oldest_age_s`, `fleet`): what a `tick` frame carries. `fleet` is inside
  the cut because it moves every second; `meta.cost` is outside it, because a rate
  that changed while the page was open would be a different conversation.

**Per-backend** (`backends[]`):

| field | meaning | example |
|---|---|---|
| `name` | backend name as given in `--backend` | `"jaguar"` |
| `url` | backend base URL | `"http://127.0.0.1:18001"` |
| `slots` | advertised capacity (`-np N`) used for admission | `2` |
| `active` | requests this backend is running **right now** — a count of live requests, so it falls back to 0 when they finish, including ones llmp retried onto another backend after this one refused | `1` |
| `queued` | tickets waiting on **this** backend's bound FIFO | `1` |
| `healthy` | health state; `false` excludes it from routing immediately | `true` |
| `warm_holder` | session whose KV cache this backend holds warm (set at admit, refreshed at release; `""` = none) | `"p3f7d9a1c55e02b8"` |
| `last_error` | detail of the last failure, `""` when clean | `""` |
| `down_since` | epoch seconds of the last Healthy→Unhealthy transition; `0` = up | `0` |
| `tps_now` | summed live-request tok/s estimates (SSE event rate; prefers llama.cpp's `timings.predicted_per_second` when present) | `38.4` |
| `tok_per_s_ewma` | EWMA of tok/s over **completed** requests (feeds future measured routing). Not a fleet rate: it is how fast one request ran, and the only figure here that says how fast the hardware decodes | `36.1` |
| `tps_smooth` | tokens/s over a 15-second exponential window fed by the token **arrivals** themselves — the headline number and the graph's series. `tps_now` is a sum of per-request estimates: `0` for a stream's first seconds, a step when a request starts, whatever the survivors say when one finishes. Same traffic, without the geometry of how it was cut up | `34.9` |
| `tps_1m` `tps_5m` `tps_15m` | the same kernel at 1-, 5- and 15-minute windows — top's load averages, for tokens. 1 m says a backend is busy; 15 m says it has been busy long enough to be worth routing around. All of them decay as a function of the instant **read**, so an idle fleet falls to zero with no timer and no monitoring thread | `21.4` |
| `tps_peak` | highest one-second bucket since llmp started. Counted in whole seconds because the claim is tokens-per-**second**: a 100-token chunk flushed in 10 ms is 10 000 tok/s for 10 ms and a peak of 100 for the second that holds it. The bucket a stream ends in is never closed by a later token, so a peak is a FLOOR, never an overstatement | `44` |
| `totals` | since-start counts over completed requests — see "Load and the ledger" | see below |
| `erase_count` | successful `POST /slots {action:"erase"}` calls issued for evicted bindings (`--erase-on-evict`) | `0` |
| `oldest_lease_age_s` | age of the longest-held active lease; `0` when idle — wedged-request visibility | `4.2` |
| `slots_state` | why the KV panel shows what it shows: `ok`, `pending`, `unavailable`, `unsupported` (this llama-server has no `/slots`), `off` (`--no-ui-slots`; `--no-ui` does not imply it — the polling feeds `/stats`, which survives it) | `"ok"` |
| `slots_age_s` | age of the last good `/slots` read; `-1` when there is none to date. A polled value is only true of its own instant, so the age ships with it | `0.4` |
| `slots_note` | the failure or reason, verbatim (`"slots endpoint disabled (HTTP 501)"`); empty when `ok` | `""` |
| `slots_detail` | the polled rows: `{id, state, n_ctx, n_prompt, n_cache, n_predict, cache_prompt}`; `n_cache == -1` (or `n_prompt == -1`) means the backend did not report it (not "empty") | see above |
| `props_state` | why the backend fingerprint shows what it shows: `ok`, `pending` (not read yet, or deferred while down), `unavailable` (read failed — the fingerprint may be a memory, see `props_age_s`), `unsupported` (this server has no `/props` — stock llama.cpp 404s it; asked once, ever). No `off`: identity is fetched unconditionally, one read per backend per healthy epoch | `"ok"` |
| `props_age_s` | age of the last identity read; `-1` when there is none to date. It GROWS on a healthy backend on purpose — props are fetched at first health and again per down→up (a restart can change every field; uptime changes none), not on an interval — so the age answers "when did we ask this backend who it is" | `1240.6` |
| `props_note` | the failure or reason, verbatim (`"props endpoint absent (HTTP 404)"`); empty when `ok` | `""` |
| `props` | what the backend says it IS, from `GET /props`: `{build_info, model_alias, total_slots, n_ctx, vision, sleeping}`; present only when the read said at least one fact; `-1` on the numbers means *not reported*, never 0. `total_slots` — slots the PROCESS started with — is why the read exists: every busy-bar denominator follows the CONFIG `slots=N`, and when the two disagree the dashboard prints both numbers **unhighlighted** (the drift is often a deliberate concurrency cap — poor compute scaling makes the extra concurrency worthless while the extra slots keep cache warm), and that is all llmp does with it: since v0.4.1 there is no `slot_count_mismatch` console alert, because a fact the card already states is not an anomaly worth a line on every restart. The parse is tolerant of the non-standard shapes in the wild, and a backend's `chat_template` (~94% of its body) is dropped at the parse boundary — it appears nowhere in llmp | see above |
| `metrics_state` | why the scoreboard shows what it shows: `ok`, `pending`, `unavailable`, `unsupported` (no `/metrics` route, or one that answers Prometheus text instead of JSON — stock llama.cpp either way; asked once, ever), **`off`** — the default, because this poll is opt-in (`--ui-backend-metrics`); `--no-ui` does not change it either way | `"ok"` |
| `metrics_age_s` | age of the last read that produced (or carried) scoreboard numbers; `-1` when there is none. Unlike `props_age_s` this is a real poll age — these values move — so `meta.ui_backend_metrics_interval_s` ships beside it to say whether "read 26 s ago" is the cadence or a stalled poller | `3.4` |
| `metrics_note` | the failure or reason, verbatim (`"metrics endpoint answers Prometheus text, not JSON"`, `"HTTP 500"`, `"ConnectTimeout"`); empty when `ok` | `""` |
| `metrics` | the backend's own scoreboard, from `GET /metrics`: `live_*` (its instantaneous state — `live_state` is the box's word about itself at BACKEND granularity, measured to say `generating` while every `/slots` word on the same box says `idle`) and its since-start counters (`requests`, `prompt_tokens`, `reused`, `output_tokens`, `prompt_ms`, `decode_ms`) plus its conversation cache (`conv_*`). Present only when a read produced at least one fact; `-1`/`""` mean *not said* (an idle backend answers `tok_s: null` — a rendered `0.0` would be a measurement it never made). **`reused` is the BACKEND's KV reuse** over everything it has served, which is a different quantity from `totals.cache_hit` (llmp's per-request view of what the upstream reported reusing): both ship, neither is averaged into the other | see above |

**Totals** (root):

| field | meaning | example |
|---|---|---|
| `bindings` | live session→backend bindings | `3` |
| `queue_depth` | total waiting tickets (global FIFO + bound FIFOs) | `1` |
| `requests_in_flight` | requests inside the pipeline | `1` |
| `clients_active` | open client connections | `12` |
| `queued_oldest_age_s` | wait time of the head-of-queue waiter; `0` when no queue | `2.5` |
| `fleet` | load windows + ledger for the whole fleet. The windows are fed by the fleet's own arrivals, which is **the same number** as the sum of the backends — an exponential kernel is linear — so the header and the cards cannot disagree. `tps_peak` is the fleet's own busiest second and can exceed every backend's (two backends busy in the same second is one fast fleet-second); `totals.peak_active` is the most live sessions held at one instant, so it is neither the sum nor the max of the per-backend peaks | see below |

### Load and the ledger

Every rate on this page is an estimate of **now**; the ledger is a **count** of the
run. They are built differently on purpose.

The load windows are an exponential kernel over the arrival process, normalised by
its own area — `rate(t) = ∫ tokens(τ)·e^-(t-τ)/T dτ / T` — which is the same
construction as `top`'s 1/5/15-minute load averages, applied to tokens:

- **A steady fleet reads true.** The kernel's area is 1, so a constant R reads R on
  every window: not 12 because an estimator is slow to learn, not 400 because a
  chunk landed. (Tokens arrive in lumps — llmp throttles progress to one event per
  second per stream — so the reading carries a bias of about Δ/2T: ~3% under on the
  15-second window, a fraction of a percent on the minute and above.)
- **No timer.** The kernel decays as a function of the instant READ. Nothing ticks,
  so an idle fleet's rate falls to zero on its own and every reader — stream, poll,
  one `curl` — sees the value for its own instant. llmp has no monitoring thread to
  do the ticking, and a snapshot rendered with a stamp older than the newest event
  reads the undecayed sum rather than something inflated.
- **Linear,** so `fleet` is the sum of the backends and the two cannot drift.

**The since-start ledger** (`totals`, on every backend and in `fleet`) counts
`EvRequestDone`, exactly one event per request, streamed or not (§7.3), and takes
its token figures from the upstream's own response `timings`. Nothing here decays,
and all of it **resets when llmp restarts**: a ledger for this run, not a database.

| field | meaning | example |
|---|---|---|
| `requests` | completed requests since llmp started | `431` |
| `requests_timed` | of those, the ones whose upstream sent response timings — the denominator that keeps `tokens_in` honest. A fleet "priced at $0" because nothing reported a prompt count has a coverage gap, not a cheap fleet | `429` |
| `tokens_in` | prompt tokens, counted for `requests_timed` only | `1180400` |
| `tokens_out` | completion tokens, counted from the relayed stream, so known for every request | `96120` |
| `tokens_cached` | of those prompt tokens, the ones served from the backend's own cache (`timings.cache_n`) — the tokens prefix-caching kept from being recomputed | `1092300` |
| `cache_hit` | `tokens_cached / tokens_in`; `-1` when nothing reported timings. `-1` is *unknown*, not `0` | `0.9254` |
| `head_avg_s` | mean seconds to the response head over the requests that were timed; `-1` when none. The same instant the completed table prints as `ttft` — `EvRequestDone` carries no separate first-token stamp (the C8 fact set, llmp-spec §5.6), so this is named after the field that supplies it, not after a precision we do not have. Millisecond resolution has a consequence: a head that arrives in the same millisecond as the request is indistinguishable from no head at all, so an instant backend reads `-1` here rather than `0` | `0.34` |
| `usd_priced` | what the traffic would have cost **rented from a caching API** at `meta.cost`: the prompt split by rate — `tokens_in - tokens_cached` at the prompt rate, `tokens_cached` at the cache-read rate — plus `tokens_out`. A quote, not a saving: no invoice went down, and the label says so | `0.7766` |
| `peak_active` | high-water mark of requests held at once, sampled at admit from the live-session map — so a burst that opens and closes between two snapshots still counts, and a client retry (Start per attempt, Done once) is still one request | `2` |

**The money basis** (`meta.cost` = `{usd_per_m_prompt, usd_per_m_completion,
usd_per_m_cache_read, basis}`) is **$1.50 per million prompt tokens, $0.15 per
million cache reads, $5.00 per million completion tokens**: the middle of the
December 2026 band for a generally-available hosted API, i.e. "what this traffic
would have cost rented at a mid-tier API" — the comparison a local fleet is
actually making. One set of constants in one place (`status/aggregate.hpp`), and
deliberately **not** a flag: two operators comparing two dashboards have to be
comparing the same assumption, and a flag is how two boxes silently start
printing different dollars. Cache reads are billed at **0.1x** because every
API that bills cache at all discounts it — OpenAI's automatic prefix cache
~0.5x, Anthropic's explicit cache reads 0.1x, and the DeepSeek/Kimi/Qwen-style
hosts of the open-weight models a llama.cpp fleet runs at ~0.1x or less, the
family that matches both the mechanism (transparent prefix reuse, no cache
writes to bill) and the catalog. The figure is a QUOTE of a rented bill, which
is why the field and the dashboard say *priced* and never *saved*: no real
invoice went down. The rates ride along in every full document, so the figure
is checkable by whoever reads it and not only by whoever wrote it. What it
cannot see is still what a specific account would actually pay — a different
model, a batch tier, a subscription — so read it as "tokens × stated rates",
which is exactly what it is.

**`bindings_view[]`** (capped): `session` (derived id, `p<hex>`), `backend`,
`depth` (checkpoints indexed for that session — deeper = more cached
conversation), `last_seen` (epoch s, refreshed on admit and finish).

**`recent[]`** (`RequestRecord` ring, 256/backend): `t_start` / `t_head`
(response head received) / `t_first_token` / `t_end` (epoch seconds — TTFT =
`t_first_token − t_start`), `session`, `backend`, `req_bytes`, `resp_bytes`,
`sse_events` (≈ streamed tokens), `status` (HTTP code), `client_aborted`,
`upstream_failed`, `retried` (a prior backend failed pre-head), `tps`
(completed-request tok/s estimate).

## Remote servers: SSH tunnels, no TLS

v1 has no TLS anywhere (spec §2/§8). That is deliberate: llmp binds
`127.0.0.1` by default and remote use is **SSH-tunnel-only** — `ssh -L`
supplies transport security, llmp stays a plain HTTP binary, and the API key
(prefer `$LLMP_API_KEY`, see the CLI reference above) remains a convenience
gate rather than a security boundary. Run llmp next to your backends on the
server, tunnel the one port you need:

```sh
# on the workstation: forward local 8108 → llmp on the server
ssh -N -L 8108:localhost:8108 gpu-box

# then point any OpenAI client at http://127.0.0.1:8108/v1
curl -s http://127.0.0.1:8108/stats | head -c 400
```

Backends on still-other hosts get their own tunnels **on the llmp host**
(`ssh -N -L 18002:localhost:18080 taddy-1`) and are handed to llmp as ordinary
loopback URLs (`--backend taddy-1=http://127.0.0.1:18002`).

## Running as a systemd service (Ubuntu)

Put the API key in a root-owned `0600` env file, **not** in the unit file and
**never** on `ExecStart` — a key in the command line shows up in `ps`. systemd
loads the file into the process environment, where `ps` cannot see it.

```sh
# /etc/llmp/llmp.env  (chmod 0600, chown root:root)
LLMP_API_KEY=put-your-key-here
```

```ini
# /etc/systemd/system/llmp.service
[Unit]
Description=llmp llama.cpp proxy
After=network-online.target

[Service]
Type=simple
User=llmp
EnvironmentFile=/etc/llmp/llmp.env   # 0600 root:root; not readable by User=llmp at rest,
                                     # but readable by root; the key lands in the proc env only
ExecStart=/usr/local/bin/llmp \
    --backend jaguar=http://127.0.0.1:18001,slots=2,speed=2.0 \
    --state-file /var/lib/llmp/state.json --tune speed
Restart=on-failure

[Install]
WantedBy=multi-user.target
```

Then `systemctl daemon-reload && systemctl enable --now llmp`. Notes:

- Use `EnvironmentFile=`, **not** inline `Environment=LLMP_API_KEY=...`: the
  unit file is world-readable, so an inline value leaks to any local user (and
  to `systemctl show`).
- Every non-secret setting (`--host`, `--port`, `--backend`, …) can stay on
  `ExecStart` — only the key needs the env file.
- Prefer a dedicated `User=llmp` and bind `127.0.0.1`; reach remote hosts via
  SSH tunnels (section above), not by exposing the port.

## How affinity works

llmp never sees tokens. It fingerprints what it *can* see — the request body
minus the volatile knobs (`stream`, `max_tokens`, `temperature`, … never
break affinity; changing `messages`, `tools`, or tool-call turns does, because
the server re-renders the prompt). The canonical text is hashed at
`--prefix-block` boundaries into a **checkpoint chain**; a request matches the
**deepest checkpoint** it shares with a live binding, and that session stays
**bound** to its backend for `--session-ttl`. Identity is fully derived (id =
`p<hex>` of the full digest) — clients declare nothing, which is what makes
one OpenCode process running many agents work. Placement scores each
candidate as `speed / (active + 1)` — each in-flight request takes a share of
the box — multiplied by `--warm-penalty` (0.25) when the backend holds *someone
else's* cache within `--cache-reserve` (600 s). A backend at full slots is no
candidate: its own sessions **queue** on it (their cache is there — scattering
them would pay two re-prefills), and only `--bound-full-policy spill`/`reject`
opt differently.

The §7.1 jaguar/taddy trace, step by step (jaguar speed 2.0/slots 2, taddies
1.0/slot 1, defaults):

1. **A** (new) → jaguar wins clean (2.0 > 1.0). jaguar now *warm for A*.
2. **B** (new): jaguar is A's box — `2.0/2 = 1.0`, warm penalty → `0.25`.
   Both taddies sit at a full 1.0 → tie, broken lexicographically → **taddy-1**.
3. **A finishes** — a cache is only *complete* when the request ends, so
   jaguar's warm window restarts now.
4. **C** (new): jaguar is idle but still warm-A → `2.0 × 0.25 = 0.5`;
   untouched **taddy-2** scores 1.0 → C goes there.
5. **D** (new): both taddies are full → jaguar is the only candidate →
   **jaguar**. Its cache is now shared (A's prefix and D's coexist at
   `-np 2`) — sharing costs speed, exactly as on real hardware.
6. **B and C finish** → taddy-1 warm for B, taddy-2 warm for C.
7. **B returns**: binding hit → **taddy-1**, and TTFT collapses — only the new
   suffix needs prefilling.
8. **E** (new): jaguar has D in flight → `2.0/2 = 1.0`, warm-D → `0.25`;
   taddy-2 is idle but warm-C → also `0.25`. Tie → fewer-active tie-break →
   **taddy-2**. (If D had already finished, jaguar would score a clean 2.0
   and E would land there — the trace requires D in flight; both variants are
   asserted.)

The same trace runs as `test_motivating_example` in CI (fake-clock twin:
`tests/core/test_router_motivating.cpp`, including both variants of step 8),
so this behavior is a tested contract, not a promise.

## Layout & tests

- `docs/spec/llmp/` — binding spec set; [`docs/design.md`](docs/design.md) —
  architecture onboarding; `docs/acceptance-template.md` +
  `docs/acceptance-<date>.md` — real-hardware acceptance records
- `src/<module>/` — modules (`util`, `json`, `status`, `http`, `core`,
  `llamacpp`, `proxy`, `app`); `tools/mockllama/` — test double
- `src/ui/` — the dashboard's three files (`dashboard.html`, `app.css`,
  `app.js`), embedded into `llmp_proxy` at build time; no framework, no build
  step, no third-party script
- `tests/` — unit + `tests/integration/` scenario suite over real subprocesses
- `scripts/` — `ci.sh` (gating), `topology-llama.sh` + `smoke-opencode.sh`
  (manual M5), `tune-check.py` (offline reader for the `--tune=measured` audit) and
  `load-gen.py` (simulated traffic that gives that audit something to say)

## License

MIT — see [LICENSE](LICENSE).

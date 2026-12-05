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

# 3. ask it (add "stream": true for SSE — relayed flush-per-chunk)
curl -N http://127.0.0.1:8108/v1/chat/completions \
  -H 'Content-Type: application/json' \
  -d '{"model":"qwen3-4b","messages":[{"role":"user","content":"ping"}],"stream":true}'
```

Endpoints: `POST /v1/chat/completions`, `POST /v1/completions`,
`GET /v1/models`, `GET /health`, `GET /stats`. The response header
`X-LLMP-Backend` names the backend that served the request
(`--no-backend-header` opts out). For a three-instance test topology on one
machine see [`scripts/topology-llama.sh`](scripts/topology-llama.sh); for
OpenCode end-to-end acceptance, [`scripts/smoke-opencode.sh`](scripts/smoke-opencode.sh).

## CLI reference

Generated verbatim from `llmp --help` (output as of v0.2.0; regenerate with
`llmp --help`).

```
usage: llmp [options]

All SEC arguments accept fractional seconds: "120", "0.2", "1.5s", "5m", "inf".

Secrets / environment: the API key can come from $LLMP_API_KEY instead of the
command line — a key passed as a flag is visible to any local user via `ps`.
Precedence: defaults < environment < flags (both $LLMP_API_KEY and --api-key
add to the accepted-key set; neither set = open proxy). More options may adopt
the LLMP_<FLAG> environment form later.

Backends (at least one required):
  --backend NAME=URL[,slots=N][,speed=F][,model=M]   repeatable
      URL: http://host[:port][/prefix]  (omitted port -> 80; commas inside URLs
      must be %-encoded)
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
  is checked as `Authorization: Bearer` on everything except `/health`, and is a
  convenience gate, **not** a security boundary — remote access is SSH-tunnel-only
  (see below).
- **`--health-interval 0`** disables probing entirely: backends start Healthy
  ("trust mode"). `--cache-reserve 0` disables the warm-cache reservation
  window.
- **`--log-json`** replaces the human console lines on stderr with a JSONL
  event stream (the schema is the stable dashboard contract, spec §5.4);
  `--log-file` keeps logging in append mode regardless (no rotation).
- **Exit codes:** 0 clean shutdown, 2 usage/config error, 3 listen failure.
  `SIGINT`/`SIGTERM` drain gracefully: accept stops, queued waiters get 503,
  in-flight requests finish within a 30 s grace.

## `/stats` field guide

`GET /stats` renders the full observability snapshot (pinned field list,
spec §5.3; asserted by `test_render_stats`). Example — jaguar busy with one
conversation, one taddy serving, one idle:

```json
{
  "backends": [
    {
      "name": "jaguar", "url": "http://127.0.0.1:18001",
      "slots": 2, "active": 1, "queued": 1, "healthy": true,
      "warm_holder": "p3f7d9a1c55e02b8", "last_error": "", "down_since": 0,
      "tps_now": 38.4, "tok_per_s_ewma": 36.1, "erase_count": 0,
      "oldest_lease_age_s": 4.2
    },
    {
      "name": "taddy-1", "url": "http://127.0.0.1:18002",
      "slots": 1, "active": 0, "queued": 0, "healthy": true,
      "warm_holder": "p9c02e4a77b1d6f5", "last_error": "", "down_since": 0,
      "tps_now": 0, "tok_per_s_ewma": 17.9, "erase_count": 0,
      "oldest_lease_age_s": 0
    }
  ],
  "bindings": 3, "queue_depth": 1, "requests_in_flight": 1,
  "clients_active": 12, "queued_oldest_age_s": 2.5,
  "bindings_view": [
    { "session": "p3f7d9a1c55e02b8", "backend": "jaguar",
      "depth": 6, "last_seen": 1762285001.25 }
  ],
  "recent": [
    { "t_start": 1762285000.1, "t_head": 1762285000.34,
      "t_first_token": 1762285000.9, "t_end": 1762285002.7,
      "session": "p9c02e4a77b1d6f5", "backend": "taddy-1",
      "req_bytes": 21374, "resp_bytes": 4021, "sse_events": 96,
      "status": 200, "client_aborted": false, "upstream_failed": false,
      "retried": false, "tps": 18.2 }
  ]
}
```

**Per-backend** (`backends[]`):

| field | meaning | example |
|---|---|---|
| `name` | backend name as given in `--backend` | `"jaguar"` |
| `url` | backend base URL | `"http://127.0.0.1:18001"` |
| `slots` | advertised capacity (`-np N`) used for admission | `2` |
| `active` | leases held right now (in-flight proxied requests) | `1` |
| `queued` | tickets waiting on **this** backend's bound FIFO | `1` |
| `healthy` | health state; `false` excludes it from routing immediately | `true` |
| `warm_holder` | session whose KV cache this backend holds warm (set at admit, refreshed at release; `""` = none) | `"p3f7d9a1c55e02b8"` |
| `last_error` | detail of the last failure, `""` when clean | `""` |
| `down_since` | epoch seconds of the last Healthy→Unhealthy transition; `0` = up | `0` |
| `tps_now` | summed live-request tok/s estimates (SSE event rate; prefers llama.cpp's `timings.predicted_per_second` when present) | `38.4` |
| `tok_per_s_ewma` | EWMA of tok/s over completed requests (feeds future measured routing) | `36.1` |
| `erase_count` | successful `POST /slots {action:"erase"}` calls issued for evicted bindings (`--erase-on-evict`) | `0` |
| `oldest_lease_age_s` | age of the longest-held active lease; `0` when idle — wedged-request visibility | `4.2` |

**Totals** (root):

| field | meaning | example |
|---|---|---|
| `bindings` | live session→backend bindings | `3` |
| `queue_depth` | total waiting tickets (global FIFO + bound FIFOs) | `1` |
| `requests_in_flight` | requests inside the pipeline | `1` |
| `clients_active` | open client connections | `12` |
| `queued_oldest_age_s` | wait time of the head-of-queue waiter; `0` when no queue | `2.5` |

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
- `tests/` — unit + `tests/integration/` scenario suite over real subprocesses
- `scripts/` — `ci.sh` (gating), `topology-llama.sh` + `smoke-opencode.sh`
  (manual M5)

## License

MIT — see [LICENSE](LICENSE).

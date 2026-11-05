# llmp acceptance — 2026-11-04 (real topology + OpenCode smoke)

Manual, **human-observed** acceptance per
`docs/spec/llmp/modules/app-integration.md` §4. The scripted portion was
run by the orchestrator against real `llama-server` builds; the OpenCode
provider ritual below stays open for the operator. Fill observations
directly into this file as you go.

## Environment

| item | value |
|---|---|
| llmp build (`llmp --version`) | `llmp 0.1.0 (Release, AppleClang 21.0.0.21000101)` @ 2274a1a |
| llama.cpp ref | **3de52ac38818978d6da8f386eda43a856e53714a** (0.9.0-dev, master) — pinned in `docs/spec/llama-ref.txt`; first attempt accidentally ran MacPorts 0.7.0, which surfaced the keep-alive race (fixed, see anomalies) |
| topology | jaguar :18001 `qwen3-4b` (-np 2, -c 8192, speed 2.0) · taddy-1 :18002 / taddy-2 :18003 `llama-3.2-3b` (-np 1, -c 4096, speed 1.0) — `--slots --metrics` on all three (per-backend timings are required to observe cache reuse) |
| llmp defaults used | `--port 8108`, `--cache-reserve 600`, `--session-ttl 1800`, `--warm-penalty 0.25`, `--bound-full-policy wait` |
| host | macOS arm64 (Metal), 64 GB — RAM held ≈ 12 GB across the run |

## Scripted conformance (tools/conformance/conformance.py) — 11/11 ×2 stable

- [x] `scripts/topology-llama.sh` reaches READY (all three `/health` → 200;
      llmp banner shows the 3-backend table)
- [x] `GET /stats` 200 + JSON; 3 backends healthy; **real slots parsed 2/1/1**
- [x] `GET /v1/models` union of real ids: `llama-3.2-3b`, `qwen3-4b`
- [x] SSE relay 200 + `[DONE]`; `X-LLMP-Backend` present
- [x] **Affinity**: follow-up on the same conversation bound to the same
      backend (`taddy-1 == taddy-1`, `jaguar == jaguar` across runs)
- [x] **REAL KV reuse**: follow-up `timings.prompt_n` **377 → 15** tokens
      (wall prompt_ms 89 → 22 ms). Honest signal is `prompt_n`, not
      prompt_ms (continuation overhead inverted the first attempt)
- [x] **Spreading under concurrency**: 4-way burst → `jaguar, taddy-1,
      taddy-2` (sequential small requests legitimately ride the fastest
      idle backend — that is speed-weighted scoring, not a spread failure)
- [x] non-stream completion 200 + `choices` passthrough
- [x] **§6.1 volatility**: changing only `temperature`/`max_tokens` keeps
      the binding (`jaguar`) and still hits the cache

## Anomalies found (all root-caused + fixed, committed 04a8ef1)

1. **Keep-alive race** (http §8): llama.cpp ≤ 0.7.x closes idle keep-alive
   connections after 3 s; llmp's pool reaps at 120 s. A reused-connection
   `SendFailed` before any head was treated as a backend transport failure
   → `DOWN` → rebind storm → user-visible 502 on healthy fleets. Fix: one
   transparent reconnect before the head (post + stream paths), pinned by
   two new `test_client` tests (`close_live()` server-side idle-close
   simulation).
2. **Busy-slot leak** (http): the first cut of that retry loop dropped
   `release(-1,false)` on `post_stream`'s head-failure path — raced
   attempts permanently exhausted the Client → self-inflicted
   `TooManyConns`. Pinned with `busy_conns()==0` after the stream race.
3. **Health misclassification** (proxy §7.3): the stream path mapped every
   pre-head error to retry + `on_health(DOWN)` — including local
   `TooManyConns` (observed: `backend taddy-2 DOWN (TooManyConns)` while
   all servers were fine). The non-stream path already special-cased it
   (500, no retry, no health hit); the stream path now mirrors that.

## OpenCode smoke (operator — human-observed)

Provider snippet (add to `~/.config/opencode/opencode.json`, see
`scripts/smoke-opencode.sh` for the exact block): custom provider `llmp`,
`@ai-sdk/openai-compatible`, `baseURL: http://127.0.0.1:8108/v1`.

| session | model | turn-1 backend | turn-2 backend | TTFT turn-1 | TTFT turn-2 |
|---|---|---|---|---|---|
| A (ALPHA-7) | qwen3-4b | | | | |
| B (BRAVO-7) | llama-3.2-3b | | | | |
| C (CHARLIE-7) | llama-3.2-3b | | | | |

- [ ] TTFT drops on turn 2 for each session (binding hit → prefix cache reused)
- [ ] `/stats` `bindings_view` session→backend unchanged across turns
- [ ] §7.1 jaguar behavior: fast box wins new conversations while idle;
      warm-for-another-session penalty routes new conversations to a taddy;
      saturated jaguar queues bound waiters instead of scattering
- [ ] Queue under saturation: `queue_depth`/`queued_oldest_age_s` move then
      drain to 0; 429 only at `--queue-timeout`

## Raw /stats snapshot (post-conformance, idle)

```
jaguar   slots 2  active 0  healthy  warm_holder p248eb8a3fa51e131  tok_per_s_ewma 138.4
taddy-1  slots 1  active 0  healthy  warm_holder p7351e2fef3681b7e  tok_per_s_ewma 135.2
taddy-2  slots 1  active 0  healthy  ...
queue_depth 0  queued_oldest_age_s 0  bindings_total 4
```

## Notes / anomalies

- The §4 snippet's `<same>` model wording and jaguar-only `--metrics` were
  treated as illustrative, consistent with decision #20 (two GGUFs) —
  conformance needs per-backend timings, so all three run `--metrics`.
- Current llama.cpp master has no idle keep-alive close flag (only
  `-to/--timeout` 3600 s) — the transparent-reconnect fix matters mostly
  for the 0.7.x fleet, and for any future proxy/LB hop in front of
  llama-server.

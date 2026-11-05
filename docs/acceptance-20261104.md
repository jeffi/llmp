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
| topology | **single-model fleet** — jaguar :18001 `qwen3-4b` (-np 2, -c 16384, speed 2.0) · taddy-1 :18002 / taddy-2 :18003 `qwen3-4b` (-np 1, -c 8192, speed 1.0) — same GGUF on all three (`--slots --metrics` throughout). v1 does NOT route by model (spec §1), so a single model keeps the served id honest; §7.1's demo is speed/slot heterogeneity, not model heterogeneity. Contexts raised from the §4 snippet's 8192/4096 because llama.cpp SPLITS `-c` across slots and OpenCode's build agent sends ~5.7 K tokens (→ 8 K/slot). |
| llmp defaults used | `--port 8108`, `--cache-reserve 600`, `--session-ttl 1800`, `--warm-penalty 0.25`, `--bound-full-policy wait` |
| host | macOS arm64 (Metal), 64 GB — RAM held ≈ 12 GB across the run |

## Scripted conformance (tools/conformance/conformance.py) — 11/11 ×2 stable

- [x] `scripts/topology-llama.sh` reaches READY (all three `/health` → 200;
      llmp banner shows the 3-backend table)
- [x] `GET /stats` 200 + JSON; 3 backends healthy; **real slots parsed 2/1/1**
- [x] `GET /v1/models` = the served id `qwen3-4b` (single-model fleet)
- [x] SSE relay 200 + `[DONE]`; `X-LLMP-Backend` present
- [x] **Affinity**: follow-up on the same conversation bound to the same
      backend (`taddy-1 == taddy-1`, `jaguar == jaguar` across runs)
- [x] **REAL KV reuse**: follow-up `timings.prompt_n` **380 → 15** tokens
      (wall prompt_ms 97 → 23 ms). Honest signal is `prompt_n`, not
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

Provider config (V2 format — add under `providers` in
`~/.config/opencode/opencode.json`; `scripts/smoke-opencode.sh` prints the
exact block). Key correction: the script originally emitted the **V1** shape
(`provider` / `npm` / `options.baseURL`), which v2.0.32 leaves INACTIVE →
`Error: Model unavailable: llmp/<model>`. V2 wants `providers`, `package:
"@opencode/ai/providers/openai-compatible"`, `settings.baseURL`, explicit
`models` map, and `apiKey: "not-needed"`. Verified: `opencode models | grep
llmp` lists `llmp/qwen3-4b`, and a scripted two-turn run recalled the token
(turn-1 "OK", turn-2 "ZULU-9").

| session | model | turn-1 backend | turn-2 backend | TTFT turn-1 | TTFT turn-2 |
|---|---|---|---|---|---|
| A (ALPHA-7) | qwen3-4b | | | | |
| B (BRAVO-7) | qwen3-4b | | | | |
| C (CHARLIE-7) | qwen3-4b | | | | |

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

## Notes / anomalies (spec-conformance corrections)

- **Single-model fleet (this run supersedes the earlier two-GGUF run).** My
  first M5b topology ran qwen3-4b on jaguar and llama-3.2-3b on the taddies,
  reading §4's `<same>` as loose. That was WRONG: v1 deliberately does not
  route by model (spec §1 non-goal; `RouteRequest.model` is passthrough), so
  a mixed fleet lets an `llmp/qwen3-4b` request be served by another
  backend's weights — the id would mislabel the reply. §4's `<same>` is
  correct; the fleet now runs Qwen3-4B on all three (jaguar -np 2 speed 2.0,
  taddies -np 1 speed 1.0 — the §7.1 demo is speed/slot, not model, spread).
- **Context sizing vs the §4 snippet.** llama.cpp SPLITS `-c` across slots
  (`-c 8192 -np 2` → 4096/slot), and OpenCode's build agent sends ~5.7 K
  tokens of system+tools, so the snippet's 8192/4096 threw
  "request exceeds the available context size". Raised to 16384/8192 (8 K
  per slot), still within the ~12–15 GB RAM budget.
- All three run `--metrics` (per-backend timings are required to observe
  cache reuse); §4's jaguar-only `--metrics` was illustrative.
- Current llama.cpp master has no idle keep-alive close flag (only
  `-to/--timeout` 3600 s) — the transparent-reconnect fix matters mostly
  for the 0.7.x fleet, and for any future proxy/LB hop in front of
  llama-server.

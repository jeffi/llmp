# llmp acceptance — @DATE@ (real topology + OpenCode smoke)

Manual, **human-observed** acceptance per
`docs/spec/llmp/modules/app-integration.md` §4. Created idempotently by
`scripts/smoke-opencode.sh` from `docs/acceptance-template.md`. The scripts
prepare and record; they never assert. Fill observations directly into this
file as you go.

## Environment

| item | value |
|---|---|
| llmp build (`llmp --version`) | |
| llama.cpp ref (record in `docs/spec/llama-ref.txt` after the conformance pass) | |
| topology | **single-model fleet** (spec §4 `-m <same>`; v1 does not route by model, so all three load Qwen3-4B to keep the served id honest) — jaguar :18001 (-np 2, -c 16384, speed 2.0) · taddy-1 :18002 / taddy-2 :18003 (-np 1, -c 8192, speed 1.0) |
| llmp defaults used | `--port 8108`, `--cache-reserve 600`, `--session-ttl 1800`, `--warm-penalty 0.25`, `--bound-full-policy wait` |

## Checklist

- [ ] `scripts/topology-llama.sh` reaches READY (all three `/health` → 200 within
      ~120 s; llmp startup banner shows the 3-backend table)
- [ ] Provider snippet added to `~/.config/opencode/opencode.json`;
      `opencode models` lists `llmp/qwen3-4b` (V2 config — see smoke script)
- [ ] Turn-1/turn-2 placement + TTFT recorded (watch the llmp console `done`
      lines, `X-LLMP-Backend`, or `curl -s http://127.0.0.1:8108/stats`):

      | session | model | turn-1 backend | turn-2 backend | TTFT turn-1 | TTFT turn-2 |
      |---|---|---|---|---|---|
      | A (ALPHA-7) | qwen3-4b | | | | |
      | B (BRAVO-7) | qwen3-4b | | | | |
      | C (CHARLIE-7) | qwen3-4b | | | | |

- [ ] **TTFT drops on turn 2** for each session (binding hit → llama.cpp prefix
      cache reused; spec §6 affinity + §7.1 step 7)
- [ ] **/stats affinity stable**: `bindings_view` session→backend unchanged
      across turns; `bindings` count grows by the session count, not more;
      `warm_holder` per backend consistent with the last finished request
- [ ] **§7.1 jaguar behavior**: the fast box wins new conversations while idle;
      while jaguar is *warm for another session* its score is penalized
      (`--warm-penalty 0.25`) so new conversations prefer an idle taddy; a
      saturated jaguar queues bound waiters (`--bound-full-policy wait`)
      rather than scattering the conversation
- [ ] Queue behavior under saturation noted (run the burst section below):
      `queue_depth` / `queued_oldest_age_s` move, then drain to 0; 429 only at
      `--queue-timeout`

## Raw /stats snapshots

Paste `curl -s http://127.0.0.1:8108/stats` output (or the `backends` +
`bindings_view` slices) between turns here:

```
```

## Notes / anomalies


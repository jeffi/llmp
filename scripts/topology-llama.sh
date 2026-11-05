#!/usr/bin/env bash
# topology-llama.sh — real-hardware 3-instance llama.cpp + llmp topology (M5).
# Dev/manual-gated; NOT part of scripts/ci.sh. Contract:
# docs/spec/llmp/modules/app-integration.md §4.
#
# Topology (single Mac, 64 GB, Metal; RAM ≈ 3 × ~2.5 GB model + KV ≈ 12–15 GB):
#   jaguar   Qwen3-4B-Q4_K_M  :18001  -np 2  -c 16384 --slots --metrics   speed=2.0
#   taddy-1  Qwen3-4B-Q4_K_M  :18002  -np 1  -c 8192  --slots             speed=1.0
#   taddy-2  Qwen3-4B-Q4_K_M  :18003  -np 1  -c 8192  --slots             speed=1.0
#
# NOTE on context sizes: llama.cpp SPLITS -c across slots (-c 8192 -np 2 →
# 4096/slot), and the §4 snippet's 8192/4096 is too small for real agent
# prompts (OpenCode's build agent sends ~5.7 K tokens of system + tools →
# "request exceeds the available context size"). 16384/8192 gives every
# slot 8 K. RAM ≈ 12–15 GB across the fleet, within budget.
#
# NOTE on GGUFs: all three run the SAME model (Qwen3-4B-Q4_K_M), matching
# app-integration.md §4 `-m <same>`. v1 DELIBERATELY does NOT route by model
# (llmp-spec §1: "multi-model routing … out of scope"; RouteRequest.model is
# passthrough + a future v2 key) and never validates the request `model`
# against a backend's loaded weights. A mixed-model fleet would therefore let
# an llmp/qwen3-4b request be answered by a different backend's weights — the
# model id would mislabel the weights that replied. §7.1's affinity demo needs
# SPEED/SLOT heterogeneity (jaguar -np 2 speed 2.0 vs taddies -np 1 speed 1.0),
# not different models, so a single model keeps the ids honest. --alias pins
# the id (qwen3-4b) that /v1/models serves to scripts/smoke-opencode.sh.
#
# Usage:
#   scripts/topology-llama.sh            start all 4 procs, wait READY, stay foreground
#   scripts/topology-llama.sh --stop     kill by pidfile (logs/topology/*.pid)
#   scripts/topology-llama.sh --status   pid/liveness + GET /health per backend
#   scripts/topology-llama.sh --help     this text
#
# Environment knobs:
#   LLAMA_SERVER  llama-server binary
#                 (default: PATH, else ./llama.cpp/build/bin/llama-server)
#   MODELS_DIR    GGUF directory (default ./models — gitignored, pre-download,
#                 e.g. Qwen/Qwen3-4B-GGUF; same Q4_K_M file used for all three)
#   LLMP_BIN      llmp binary (default ./build/mac-release/llmp if present,
#                 else ./build/mac-debug-asan/llmp — presets: mac-debug,
#                 mac-debug-asan, mac-tsan, mac-release, ubuntu-gcc-*)
#
# Deps: bash (macOS 3.2 ok — no associative arrays/mapfile), curl, python3-free.
set -euo pipefail
cd "$(dirname "$0")/.."

LOG_DIR="logs/topology"
LOAD_BUDGET_S=120                     # total budget for all three /health 200
MODEL_ID="qwen3-4b"                    # single model fleet id (see NOTE on GGUFs)
JAGUAR_MODEL="${MODELS_DIR:-models}/Qwen3-4B-Q4_K_M.gguf"
TADDY_MODEL="${MODELS_DIR:-models}/Qwen3-4B-Q4_K_M.gguf"   # SAME as jaguar

NAMES=(jaguar taddy-1 taddy-2)
PORTS=(18001 18002 18003)

say()  { printf '%s\n' "$*"; }
warn() { printf 'topology: %s\n' "$*" >&2; }
die()  { printf 'topology: %s\n' "$*" >&2; exit 1; }

usage() {
  cat <<'EOF'
topology-llama.sh — 3-instance llama.cpp + llmp topology on this machine (M5).

Usage:
  scripts/topology-llama.sh            start all 4 procs, wait READY, stay foreground
  scripts/topology-llama.sh --stop     kill by pidfile (logs/topology/*.pid)
  scripts/topology-llama.sh --status   pid/liveness + GET /health per backend
  scripts/topology-llama.sh --help     this text

Topology (ports 18001-3; llmp on :8108):
  jaguar   Qwen3-4B-Q4_K_M  -np 2  -c 16384 --slots --metrics   speed=2.0
  taddy-1  Qwen3-4B-Q4_K_M  -np 1  -c 8192  --slots             speed=1.0
  taddy-2  Qwen3-4B-Q4_K_M  -np 1  -c 8192  --slots             speed=1.0

Environment knobs:
  LLAMA_SERVER  llama-server binary (default: PATH, else ./llama.cpp/build/bin/llama-server)
  MODELS_DIR    GGUF directory (default ./models — gitignored, pre-download)
  LLMP_BIN      llmp binary (default ./build/mac-release/llmp, else ./build/mac-debug-asan/llmp)

Logs: logs/topology/<name>.log + llmp console; pidfiles logs/topology/<name>.pid.
Manual/dev-gated (not CI). Contract: docs/spec/llmp/modules/app-integration.md §4.
EOF
}

health_code() {  # $1=port → prints HTTP code (000 on connect failure)
  curl -s -o /dev/null -m 2 -w '%{http_code}' "http://127.0.0.1:$1/health" 2>/dev/null || true
}

pid_of() {  # $1=name → prints pid if pidfile exists, else nothing
  [[ -f "$LOG_DIR/$1.pid" ]] && cat "$LOG_DIR/$1.pid" || true
}

alive() {  # $1=pid
  [[ -n "$1" ]] && kill -0 "$1" 2>/dev/null
}

resolve_llama_server() {
  if [[ -n "${LLAMA_SERVER:-}" ]]; then
    command -v "$LLAMA_SERVER" >/dev/null 2>&1 || [[ -x "$LLAMA_SERVER" ]] \
      || die "LLAMA_SERVER=$LLAMA_SERVER not executable"
    LLAMA_SERVER_RESOLVED="$LLAMA_SERVER"
  elif [[ -x llama.cpp/build/bin/llama-server ]]; then
    # Prefer the local checkout over a PATH install: conformance runs must
    # match the commit pinned in docs/spec/llama-ref.txt (a stale MacPorts
    # 0.7.0 on PATH once ran the topology by accident — old behavior,
    # misleading results).
    LLAMA_SERVER_RESOLVED="$PWD/llama.cpp/build/bin/llama-server"
  elif command -v llama-server >/dev/null 2>&1; then
    LLAMA_SERVER_RESOLVED="$(command -v llama-server)"
  else
    die "llama-server not found. Set LLAMA_SERVER=... or build it:
  git clone https://github.com/ggml-org/llama.cpp && cmake -B llama.cpp/build -S llama.cpp && cmake --build llama.cpp/build -j --target llama-server"
  fi
}

resolve_llmp_bin() {
  local bin="${LLMP_BIN:-}"
  if [[ -z "$bin" ]]; then
    if [[ -x build/mac-release/llmp ]]; then bin=build/mac-release/llmp
    elif [[ -x build/mac-debug-asan/llmp ]]; then bin=build/mac-debug-asan/llmp
    fi
  fi
  [[ -n "$bin" && -x "$bin" ]] || die "no llmp binary found (build/mac-release/llmp, build/mac-debug-asan/llmp).
  Build one: cmake --preset mac-release && cmake --build --preset mac-release --parallel
  (or set LLMP_BIN=/path/to/llmp)"
  LLMP_BIN_RESOLVED="$bin"
}

start_llama() {  # $1=name $2=modelfile $3=port  rest=extra llama-server args
  local name="$1" model="$2" port="$3"; shift 3
  local pid; pid="$(pid_of "$name")"
  if alive "$pid"; then die "$name already running (pid $pid) — scripts/topology-llama.sh --stop first"; fi
  [[ -f "$model" ]] || die "missing GGUF $model — pre-download into ${MODELS_DIR:-models}/ (gitignored):
  e.g. Hugging Face Qwen/Qwen3-4B-GGUF (Qwen3-4B-Q4_K_M.gguf) — the same file
       is used for all three backends (single-model fleet; see NOTE on GGUFs)"
  say "starting $name: $LLAMA_SERVER_RESOLVED -m $model --port $port $*"
  "$LLAMA_SERVER_RESOLVED" -m "$model" --port "$port" "$@" \
    >"$LOG_DIR/$name.log" 2>&1 &
  echo $! > "$LOG_DIR/$name.pid"
}

start_llmp() {
  local pid; pid="$(pid_of llmp)"
  if alive "$pid"; then die "llmp already running (pid $pid) — scripts/topology-llama.sh --stop first"; fi
  say "starting llmp: $LLMP_BIN_RESOLVED (console + $LOG_DIR/llmp.log)"
  # tee keeps console live while the file gets the full log; $! is llmp's pid.
  "$LLMP_BIN_RESOLVED" \
    --backend "jaguar=http://127.0.0.1:${PORTS[0]},slots=2,speed=2.0" \
    --backend "taddy-1=http://127.0.0.1:${PORTS[1]},slots=1,speed=1.0" \
    --backend "taddy-2=http://127.0.0.1:${PORTS[2]},slots=1,speed=1.0" \
    > >(tee "$LOG_DIR/llmp.log") 2>&1 &
  echo $! > "$LOG_DIR/llmp.pid"
  LLMP_PID=$!
}

stop_pidfile() {  # $1=name; TERM, grace, KILL; silent when not running
  local name="$1" pid
  pid="$(pid_of "$name")"
  if ! alive "$pid"; then rm -f "$LOG_DIR/$name.pid"; return 0; fi
  say "stopping $name (pid $pid)"
  kill -TERM "$pid" 2>/dev/null || true
  local waited=0
  while alive "$pid" && (( waited < 10 )); do sleep 1; waited=$((waited + 1)); done
  if alive "$pid"; then warn "$name ignored TERM; sending KILL"; kill -KILL "$pid" 2>/dev/null || true; fi
  rm -f "$LOG_DIR/$name.pid"
}

stop_all() {
  stop_pidfile llmp
  local n
  for n in "${NAMES[@]}"; do stop_pidfile "$n"; done
}

on_signal() {
  warn "signal received — shutting topology down"
  stop_all
  exit 0
}

wait_ready() {
  local deadline i code all
  deadline=$(( $(date +%s) + LOAD_BUDGET_S ))
  while :; do
    all=1
    for i in 0 1 2; do
      code="$(health_code "${PORTS[$i]}")"
      [[ "$code" == "200" ]] || all=0
    done
    [[ "$all" == "1" ]] && return 0
    if (( $(date +%s) >= deadline )); then
      for i in 0 1 2; do
        warn "${NAMES[$i]} :${PORTS[$i]} /health -> $(health_code "${PORTS[$i]}")"
      done
      return 1
    fi
    sleep 1
  done
}

do_status() {
  local i name pid code
  say "topology status (pidfiles in $LOG_DIR/)"
  for i in 0 1 2; do
    name="${NAMES[$i]}"
    pid="$(pid_of "$name")"
    if alive "$pid"; then
      code="$(health_code "${PORTS[$i]}")"
      say "  $name  RUNNING pid=$pid  :${PORTS[$i]} /health -> $code"
    else
      say "  $name  not running"
    fi
  done
  pid="$(pid_of llmp)"
  if alive "$pid"; then
    code="$(health_code 8108)"
    say "  llmp     RUNNING pid=$pid  :8108 /health -> $code"
  else
    say "  llmp     not running"
  fi
}

case "${1:-}" in
  -h|--help)
    usage
    ;;
  --status)
    do_status
    ;;
  --stop)
    stop_all
    say "topology stopped (pidfiles cleared)"
    ;;
  "")
    resolve_llama_server
    resolve_llmp_bin
    mkdir -p "$LOG_DIR"
    trap on_signal INT TERM   # installed early: cleanup covers Ctrl-C during model load
    say "llama-server : $LLAMA_SERVER_RESOLVED"
    say "llmp         : $LLMP_BIN_RESOLVED"
    say "logs         : $LOG_DIR/"
    # NOTE (M5c conformance): llama.cpp <= 0.7.x closed idle keep-alive
    # connections after a 3 s default — far sooner than llmp's 120 s pool
    # reap — causing transparently-handled reconnect races (llmp now retries
    # a dead pooled conn once before the head, http §8). Current master has
    # no idle-close timeout (only -to/--timeout read/write, default 3600 s),
    # so no server-side flag is needed here.
    start_llama jaguar  "$JAGUAR_MODEL" "${PORTS[0]}" -np 2 -c 16384 --slots --metrics --alias "$MODEL_ID"
    start_llama taddy-1 "$TADDY_MODEL"  "${PORTS[1]}" -np 1 -c 8192  --slots --metrics --alias "$MODEL_ID"
    start_llama taddy-2 "$TADDY_MODEL"  "${PORTS[2]}" -np 1 -c 8192  --slots --metrics --alias "$MODEL_ID"
    say "waiting up to ${LOAD_BUDGET_S}s for model load (3 × /health 200)..."
    if ! wait_ready; then
      warn "not all backends healthy within ${LOAD_BUDGET_S}s — see $LOG_DIR/*.log; stopping"
      stop_all
      exit 1
    fi
    start_llmp
    say ""
    say "READY — OpenAI endpoint http://127.0.0.1:8108/v1 (llmp)"
    say "  jaguar   http://127.0.0.1:${PORTS[0]}  $MODEL_ID  slots=2 speed=2.0 (metrics on)"
    say "  taddy-1  http://127.0.0.1:${PORTS[1]}  $MODEL_ID  slots=1 speed=1.0"
    say "  taddy-2  http://127.0.0.1:${PORTS[2]}  $MODEL_ID  slots=1 speed=1.0"
    say "  stats    http://127.0.0.1:8108/stats   logs: $LOG_DIR/"
    say "Next: scripts/smoke-opencode.sh   Stop: Ctrl-C (or scripts/topology-llama.sh --stop)"
    wait "$LLMP_PID" 2>/dev/null || true
    stop_all
    ;;
  *)
    warn "unknown argument: $1"
    usage
    exit 2
    ;;
esac

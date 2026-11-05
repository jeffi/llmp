#!/usr/bin/env bash
# smoke-opencode.sh — OpenCode smoke acceptance PREP + RECORD (M5, §4).
# Dev/manual-gated; NOT part of scripts/ci.sh.
#
# This is HUMAN-OBSERVED acceptance: the script prepares the provider config,
# prints the exact commands, creates the dated acceptance file
# (docs/acceptance-YYYYMMDD.md from docs/acceptance-template.md, idempotent),
# and lists what to observe. It NEVER asserts pass/fail.
# Contract: docs/spec/llmp/modules/app-integration.md §4.
#
# Deps: bash (macOS 3.2 ok), curl (reachability note only), opencode CLI for
# the printed commands. Environment: LLMP_URL (default http://127.0.0.1:8108).
set -euo pipefail
cd "$(dirname "$0")/.."

LLMP_URL="${LLMP_URL:-http://127.0.0.1:8108}"   # llmp default --port 8108
ACC="docs/acceptance-$(date +%Y%m%d).md"
TEMPLATE="docs/acceptance-template.md"

usage() {
  cat <<'EOF'
smoke-opencode.sh — prepare + record the OpenCode smoke acceptance (M5).

Usage:
  scripts/smoke-opencode.sh            prep: create today's acceptance file,
                                       print provider snippet + run commands
  scripts/smoke-opencode.sh --help     this text

Never asserts — observations are recorded by the operator into
docs/acceptance-YYYYMMDD.md. Run scripts/topology-llama.sh first.
EOF
}

[[ -f "$TEMPLATE" ]] || { echo "smoke: missing $TEMPLATE" >&2; exit 1; }

case "${1:-}" in
  -h|--help) usage; exit 0 ;;
  "") ;;
  *) echo "smoke: unknown argument: $1" >&2; usage; exit 2 ;;
esac

echo "smoke-opencode — prep for ${ACC}"

# 1) Reachability NOTE (a reminder, not an assertion — never fails the script).
if curl -sf -m 2 "${LLMP_URL}/health" >/dev/null 2>&1; then
  echo "  llmp is reachable at ${LLMP_URL} ✓"
else
  echo "  NOTE: llmp not reachable at ${LLMP_URL} — start the topology first:"
  echo "        scripts/topology-llama.sh   (3 llama-server + llmp, READY banner)"
fi

# 2) Idempotent acceptance file: create from template once; never clobber.
if [[ -f "$ACC" ]]; then
  echo "  acceptance file exists — left untouched: ${ACC}"
else
  sed "s/@DATE@/$(date +%F)/" "$TEMPLATE" > "$ACC"
  echo "  created ${ACC} from ${TEMPLATE}"
fi

# 3) Provider snippet for ~/.config/opencode/opencode.json (merge into
#    "providers" — V2 format; verified against opencode v2.0.32. The old
#    V1 shape ("provider"/"npm"/"options") is what the first version of
#    this script printed; it leaves the provider inactive → "Error: Model
#    unavailable: llmp/<model>". Custom providers list models explicitly;
#    the id matches topology-llama.sh --alias (single-model fleet: v1 does
#    NOT route by model, so only the model the backends actually load is
#    listed — listing one the taddies don't serve would mislabel weights).
#    apiKey is a placeholder (llmp sends/requires none).
cat <<'EOF'

1) Add this provider to ~/.config/opencode/opencode.json
   (merge under "providers"; model id matches topology-llama.sh --alias):

   {
     "$schema": "https://opencode.ai/config.json",
     "providers": {
       "llmp": {
         "name": "llmp (KV-affinity proxy)",
         "package": "@opencode/ai/providers/openai-compatible",
         "settings": { "baseURL": "http://127.0.0.1:8108/v1",
                       "apiKey": "not-needed" },
         "models": {
           "qwen3-4b": { "name": "Qwen3-4B (jaguar + taddies)" }
         }
       }
     }
   }

   Check: `opencode models | grep llmp` lists llmp/qwen3-4b.

2) Turn 1 — three concurrent sessions on the SAME model (spreads across the
   three backends; grows each conversation's prefix):

   opencode run -m llmp/qwen3-4b "Remember the token ALPHA-7.   Reply with OK only." &
   opencode run -m llmp/qwen3-4b "Remember the token BRAVO-7.   Reply with OK only." &
   opencode run -m llmp/qwen3-4b "Remember the token CHARLIE-7. Reply with OK only." &
   wait

3) Turn 2 — continuation per session (-c continues the most recent session;
   when sessions interleave, pass the session id printed in turn 1 instead:
   `opencode run --session <id> ...`):

   opencode run -c "What token did I ask you to remember? Answer in one word."

4) Watch while running (record into the acceptance file):
   - llmp console: `done` lines carry backend + ttft; `bind` lines the reason
     (prefix|load|spill); also curl -s http://127.0.0.1:8108/stats
   - TTFT DROPS on turn 2 per session (prefix cache hit)
   - /stats affinity stability: bindings_view session→backend unchanged across
     turns; warm_holder tracks the last finished request
   - §7.1 jaguar behavior: new conversations avoid a busy-but-warm jaguar
     (warm penalty 0.25) and pick an idle taddy; bound waiters queue on their
     backend (--bound-full-policy wait) instead of scattering
   - fill the placement/TTFT table + paste /stats snapshots into the file
EOF

echo
echo "Prepared. Observations go into ${ACC} — this script asserts nothing."

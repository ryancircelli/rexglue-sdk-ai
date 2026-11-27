#!/bin/bash
# SPDX-License-Identifier: 0BSD
# Shared helpers for gate-bo2.sh and gate-nfsmw.sh on the v0.11 engine (sourced, not run).
# Differences from the v0.10 gates (/tmp/bo2/metal360-sdk-branch/gate): the SDK is not copied into the game tree;
# the game builds against REXSDK_DIR=<sdk-tree> directly; the game glue comes from the SDK tree (port-glue/<game>)
# laid over the trunk skeleton; generated code is the v0.11 codegen output named by GATE_<GAME>_GENERATED.
GATE_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
OLD_GATE=/tmp/bo2/metal360-sdk-branch/gate
TRUNK_REPO=${GATE_TRUNK_REPO:-${HOME}/dev/bo2-360-nx}
TRUNK_COMMIT=${GATE_TRUNK_COMMIT:-f5cf20c3a8a78f27e47d22511ec9a73046617c49}
RUNQ_BIN=${HOME}/Games/Xbox360/bo2-build/runq/bin
BQ=$RUNQ_BIN/buildq
RQ=$RUNQ_BIN/runq
INPUTS=${GATE_INPUTS:-$OLD_GATE/inputs}
NINJA=/opt/homebrew/bin/ninja
V011_WORK=${GATE_V011_WORK:-/tmp/bo2/metal360-v011-metal-port}

log() { echo "[$(date +%H:%M:%S)] $*" | tee -a "$OUT/gate.log" >&2; }

# verdict GAME PASS|FAIL DETAILS: the last line of the script, also saved to $OUT/verdict.txt.
verdict() {
  local line="GATE $1: $2 $3"
  echo "$line" > "$OUT/verdict.txt"
  echo "$line" >> "$OUT/gate.log"
  echo "$line"
  [ "$2" = PASS ] && exit 0 || exit 1
}

# sdk_tree_ok SDK: a v0.11 rexglue tree (src/gpu/xenos and src/hid exist).
sdk_tree_ok() {
  [ -f "$1/CMakeLists.txt" ] && [ -d "$1/src/gpu/xenos" ] && [ -d "$1/src/hid" ]
}

# prep_src GAME SDK GLUE_DIR GENERATED_DIR: $OUT/src = trunk skeleton (git archive, no sdk/) with games/<GAME>
# overlaid by GLUE_DIR (generated/ excluded) and games/<GAME>/generated filled from GENERATED_DIR.
prep_src() {
  local game="$1" sdk="$2" glue="$3" gen="$4" src="$OUT/src"
  sdk_tree_ok "$sdk" || { log "$sdk is not a v0.11 rexglue tree"; return 1; }
  [ -d "$glue" ] || { log "no glue at $glue"; return 1; }
  [ -d "$gen" ] && [ -n "$(ls -A "$gen" 2>/dev/null | head -1)" ] && find "$gen" -name sources.cmake | grep -q . \
    || { log "no frozen generated code at $gen (the /tmp cleaner removes it): the build will run codegen"; gen=""; }
  if [ -e "$src" ]; then
    [ -f "$src/.gate-src" ] || { log "$src exists and is not a gate copy; refusing to replace it"; return 1; }
    rm -r "$src"
  fi
  mkdir -p "$src" && touch "$src/.gate-src"
  git -C "$TRUNK_REPO" archive "$TRUNK_COMMIT" -- . ':!sdk' | tar -x -C "$src" || { log "git archive failed"; return 1; }
  mkdir -p "$src/games/$game/generated"
  rsync -a --exclude=generated "$glue/" "$src/games/$game/" || { log "glue copy failed"; return 1; }
  [ -z "$gen" ] || rsync -a "$gen/" "$src/games/$game/generated/" || { log "generated copy failed"; return 1; }
  ( cd "$sdk" && { git rev-parse HEAD 2>/dev/null || echo "not a git tree"; git status --short 2>/dev/null | head -20; } ) > "$OUT/sdk-source.txt"
  log "src ready: $game, trunk skeleton $TRUNK_COMMIT, glue $glue, generated $gen, sdk $sdk ($(head -1 "$OUT/sdk-source.txt"))"
}

# control_field GAME KEY: a value from the frozen v0.10 trunk control run (empty when absent).
control_field() {
  local f="$OLD_GATE/control/$1/verdict.json"
  [ -f "$f" ] && python3 -I -c 'import json,sys; v=json.load(open(sys.argv[1])).get(sys.argv[2]); print("" if v is None else v)' "$f" "$2"
}

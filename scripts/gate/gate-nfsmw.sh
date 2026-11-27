#!/bin/bash
# SPDX-License-Identifier: 0BSD
# gate-nfsmw.sh <sdk-tree> <out-dir>   (v0.11 engine)
# Builds Need for Speed Most Wanted (games/nfsmw at trunk f5cf20c3) with <sdk-tree> in place of its sdk/, then
# boots the bare executable through runq (native Metal, minimized, muted) from the saved career in inputs/nfsmw-seed
# with the scripted pad route that reaches DRIVING (nfsmw-driving.route here: Safe House to free roam) for 480 s.
# (The original fresh-profile route, /tmp/bo2/nfsmw-gameplay/input8.route, was lost.)
# PASS needs all of:
#   - the game is still running at 480 s (no self-exit, no crash)
#   - game.log shows the in-game load ('D:\Global\InGameA.bun' probe: career left the front end) and the race
#     HUD load ('D:\GLOBAL\HUDTEXRACE.BIN' probe: the car is on the road with its HUD)
#   - the game still presents frames while driving: guest_swap rate over the last 60 s of the Metal frame log
#     >= 15 fps (trunk runs 50-60 there)
# Last line: GATE nfsmw: PASS|FAIL <details>, with the control run's numbers beside this run's.
# Env: GATE_SOLO=1 runs the boot with --solo (default 0). GATE_REUSE_BUILD=1 skips the source copy and configure
# when <out-dir>/build already exists. GATE_NFS_SECONDS (default 480).
set -uo pipefail
[ $# -eq 2 ] || { echo "usage: $0 <sdk-tree> <out-dir>" >&2; exit 2; }
SDK="$(cd "$1" 2>/dev/null && pwd -P)" || { echo "no SDK tree $1" >&2; exit 2; }; mkdir -p "$2" || exit 2; OUT="$(cd "$2" && pwd -P)"
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"
B="$OUT/build"; T0=$(date +%s); SECS=${GATE_NFS_SECONDS:-480}
log "gate-nfsmw: sdk $SDK -> $OUT"

if [ "${GATE_REUSE_BUILD:-0}" = 1 ] && [ -f "$B/build.ninja" ]; then
  log "reusing $B"
else
  prep_src nfsmw "$SDK" "${GATE_NFS_GLUE:-$SDK/port-glue/nfsmw}" \
      "${GATE_NFSMW_GENERATED:-$V011_WORK/game/trunk/games/nfsmw/generated}" || verdict nfsmw FAIL "source prep failed (see $OUT/gate.log)"
  cp -c "$INPUTS/nfsmw-default.xex" "$OUT/src/games/nfsmw/default.xex"
  rm -rf "$B"
  log "configure"
  "$BQ" -- cmake -S "$OUT/src/games/nfsmw" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_OSX_ARCHITECTURES=arm64 \
      -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 "-DREXSDK_DIR=$SDK" -DREXGLUE_BUILD_HOST_TOOLS=OFF \
      "-DREXGLUE_VMA_INCLUDE_DIR=${GATE_VMA_INCLUDE_DIR:-${HOME}/dev/metal360-deps/rexglue-sdk/thirdparty/vulkan-memory-allocator/include}" -DREXGLUE_USE_METAL=ON -DREXGLUE_ENABLE_TRACY=ON -DREXGLUE_ENABLE_PERF_COUNTERS=ON -DREXGLUE_BUILD_TESTS=OFF "-DCMAKE_MAKE_PROGRAM=$NINJA" \
      > "$OUT/configure.log" 2>&1 \
    || verdict nfsmw FAIL "configure failed: $(grep -m1 -E 'CMake Error|FATAL' "$OUT/configure.log" | cut -c1-160) ($OUT/configure.log)"
  # Generated code is frozen in inputs/: make the codegen custom command a no-op so the build never reruns it.
  [ -f "$OUT/src/games/nfsmw/generated/default/sources.cmake" ] && python3 -I "$GATE_DIR/nocodegen.py" "$B" >> "$OUT/configure.log" 2>&1
fi
# No frozen generated code: run codegen first, then reconfigure so the build sees the generated sources.
if [ ! -f "$OUT/src/games/nfsmw/generated/default/sources.cmake" ] || [ -n "${GATE_CODEGEN_FORCE:-}" ]; then
  log "codegen (nfsmw)"
  "$BQ" -- cmake --build "$B" --target nfsmw_codegen > "$OUT/codegen.log" 2>&1 \
    || verdict nfsmw FAIL "codegen failed ($OUT/codegen.log)"
  ( cd "$OUT/src" && cmake -S "$OUT/src/games/nfsmw" -B "$B" ) >> "$OUT/configure.log" 2>&1
fi
T1=$(date +%s); log "build"
"$BQ" -- cmake --build "$B" > "$OUT/build.log" 2>&1 \
  || verdict nfsmw FAIL "build failed: $(grep -m1 -E 'error:|FAILED:' "$OUT/build.log" | cut -c1-200) ($OUT/build.log)"
T2=$(date +%s); log "build done in $((T2 - T1)) s"
[ -x "$B/nfsmw" ] || verdict nfsmw FAIL "no executable at $B/nfsmw"

solo=(--no-solo); [ "${GATE_SOLO:-0}" = 1 ] && solo=(--solo --timing)
rm -rf "$OUT/run"
s1=$("$RQ" submit --class proof --owner metal360gate "${solo[@]}" --name gate-nfsmw-drive --out "$OUT/run" \
     --timeout $((SECS + 240)) --env REX_AUDIO_MUTE=true --env SDL_HIDAPI_LIBUSB=0 --env SDL_JOYSTICK_HIDAPI=0 --env REX_APU_MUTE=true --env REX_UI_SDL_START_MINIMIZED=true \
     --env "NFSMW_SEED=$INPUTS/nfsmw-seed" --env "NFSMW_EXTRA_ARGS=--gpu.driver=metal --hid.drivers=sdl3,script --hid.script.file=${GATE_NFS_ROUTE:-$GATE_DIR/nfsmw-driving.route}" \
     -- "$GATE_DIR/nfsmw-run.sh" "$B/nfsmw" "{OUT}" "$SECS") \
  || verdict nfsmw FAIL "runq submit failed"
id1=$(echo "$s1" | awk '{print $2}')
log "runq job $id1"
"$RQ" wait "$id1" >> "$OUT/gate.log" 2>&1
T3=$(date +%s)

python3 -I - "$OUT" "$id1" "$((T2 - T1))" "$((T3 - T2))" "$((T3 - T0))" "$SECS" <<'EOF' > "$OUT/verdict.json"
import json, sys, os, glob, re
from datetime import datetime
out, jid, build_s, run_s, total_s, secs = sys.argv[1:7]
run = f'{out}/run'
def load(p):
    try: return json.load(open(p))
    except Exception: return None
job = load(os.path.expanduser(f'~/Games/Xbox360/bo2-build/runq/done/{jid}.json')) or {}
status = (open(f'{run}/run-status.txt').read().split() if os.path.exists(f'{run}/run-status.txt') else ['missing'])
LINE = re.compile(r'^\[?(20\d\d-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)')
ts = lambda l: datetime.strptime(LINE.match(l).group(1), '%Y-%m-%d %H:%M:%S.%f')
t0 = ingame = hud = None; av = 0; rt_after_hud = 0
try:
    for l in open(f'{run}/game.log', errors='replace'):
        if not LINE.match(l):
            continue
        if t0 is None:
            t0 = ts(l)
        if ingame is None and 'InGameA.bun' in l:
            ingame = round((ts(l) - t0).total_seconds(), 1)
        if hud is None and 'HUDTEXRACE.BIN' in l:
            hud = round((ts(l) - t0).total_seconds(), 1)
        if 'access violation' in l.lower():
            av += 1
        if hud is not None and 'Input state' in l and 'RT=255' in l:
            rt_after_hud += 1
except OSError:
    pass
swaps = []
for f in glob.glob(f'{run}/logs/frames-*.csv'):
    for l in open(f):
        p = l.split(',')
        if p[0] == 'guest_swap':
            swaps.append(int(p[2]) / 1e6)
swaps.sort()
last = swaps[-1] if swaps else 0
fps_last60 = round(sum(1 for t in swaps if t > last - 60) / 60, 1) if swaps else 0
fps_hud = None
if hud is not None and swaps:
    w = [t for t in swaps if hud + 60 <= t < hud + 150]
    fps_hud = round(len(w) / 90, 1) if w else 0
r = dict(run_status=' '.join(status), ingame_s=ingame, hud_s=hud, fps_last60=fps_last60, fps_hud60_150=fps_hud,
         frames=len(swaps), frame_log_s=round(last, 1), rt_input_lines_after_hud=rt_after_hud, access_violations=av,
         job=jid, job_exit=job.get('exit'), job_wall_s=job.get('wall_s'),
         full_speed=(job.get('conditions') or {}).get('full_speed'),
         build_s=int(build_s), run_s=int(run_s), total_s=int(total_s))
r['pass'] = status[0] == 'alive' and ingame is not None and hud is not None and fps_last60 >= 15
print(json.dumps(r, indent=1))
EOF
get() { python3 -I -c 'import json,sys; v=json.load(open(sys.argv[1])).get(sys.argv[2]); print("" if v is None else v)' "$OUT/verdict.json" "$1"; }
det="run=$(get run_status), in-game load at $(get ingame_s) s, race HUD at $(get hud_s) s, fps last 60 s=$(get fps_last60)"
det="$det, access violations=$(get access_violations)"
c=$(control_field nfsmw hud_s)
[ -n "$c" ] && det="$det; control: HUD at $c s, fps last 60 s=$(control_field nfsmw fps_last60)"
det="$det; build $(get build_s) s, run $(get run_s) s; $OUT"
[ "$(get pass)" = True ] && verdict nfsmw PASS "$det" || verdict nfsmw FAIL "$det"

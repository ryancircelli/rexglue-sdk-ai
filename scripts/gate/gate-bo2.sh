#!/bin/bash
# SPDX-License-Identifier: 0BSD
# gate-bo2.sh <sdk-tree> <out-dir>   (v0.11 engine; BO2 glue from <sdk-tree>/port-glue/bo2)
# Builds Black Ops II at trunk f5cf20c3 with <sdk-tree> in place of its sdk/, packs "BO2 Zombies.app" into
# <out-dir>, then boots it through runq twice in parallel:
#   - scene town4_fence_pistol (metal renderer, solo): log checks + golden-frame diff, judged by scene_result.json
#     the same way runq/bin/scenes_gate.sh judges it (PASS/XPASS pass; FAIL, XFAIL, NO_GOLDEN do not)
#   - route smoke.route: boot_test.sh exit 0 (log checks, perf stats present, no crash)
# Last line: GATE bo2: PASS|FAIL <details>, with the control run's numbers beside this run's.
# Env: GATE_SOLO=0 runs the scene without --solo (default 1, as scenes_gate.sh). GATE_REUSE_BUILD=1 skips
# the source copy and configure when <out-dir>/build already exists (rebuilds incrementally).
set -uo pipefail
[ $# -eq 2 ] || { echo "usage: $0 <sdk-tree> <out-dir>" >&2; exit 2; }
SDK="$(cd "$1" 2>/dev/null && pwd -P)" || { echo "no SDK tree $1" >&2; exit 2; }; mkdir -p "$2" || exit 2; OUT="$(cd "$2" && pwd -P)"
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"
B="$OUT/build"; APP="$OUT/BO2 Zombies.app"; T0=$(date +%s)
log "gate-bo2: sdk $SDK -> $OUT"

if [ "${GATE_REUSE_BUILD:-0}" = 1 ] && [ -f "$B/build.ninja" ]; then
  log "reusing $B"
else
  prep_src bo2 "$SDK" "${GATE_BO2_GLUE:-$SDK/port-glue/bo2}" \
      "${GATE_BO2_GENERATED:-$V011_WORK/game/trunk/games/bo2/generated}" || verdict bo2 FAIL "source prep failed (see $OUT/gate.log)"
  mkdir -p "$OUT/src/work/load_tu18" && cp -c "$INPUTS/bo2-default_mp.xex" "$OUT/src/work/load_tu18/default_mp.xex" && cp -c "$INPUTS/bo2-default_mp.xexp" "$OUT/src/work/load_tu18/default_mp.xexp"  # codegen input (manifest file_path)
  rm -f "$OUT/src/games/bo2/generated/rexglue.cmake"  # a v0.10 frozen tree carries its own rexglue.cmake, which clashes with the v0.11 SDK one
  grep -q GENERATED_PREFIX "$OUT/src/games/bo2/generated/default_mp/sources.cmake" 2>/dev/null || echo 'set(GENERATED_PREFIX "bo2zm")' >> "$OUT/src/games/bo2/generated/default_mp/sources.cmake"  # v0.10 frozen sources.cmake lacks the prefix the v0.11 SDK reads
  # The internet-play layer (join codes, relay, UPnP, text input) is a separate stream (PAS-48). Until the SDK carries
  # it, port-glue/bo2 builds without it and the verdict says so (online-shim marker written by the glue's CMake probe).
  [ -f "$SDK/include/rex/xam/online_link.h" ] || { touch "$OUT/online-shim"; log "SDK has no internet-play layer: the glue is built with it off"; }
  rm -rf "$B"
  log "configure"
  ( cd "$OUT/src" && "$BQ" -- cmake -S games/bo2 -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
      "-DCMAKE_C_FLAGS=-march=armv8-a" "-DCMAKE_CXX_FLAGS=-march=armv8-a" \
      -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
      -DCMAKE_BUILD_RPATH=@executable_path -DBO2ZM_GUEST_MEMORY_PLAIN=ON -DBO2ZM_DEBUG_LINES=OFF -DBO2ZM_DEVLINK=OFF \
      "-DREXGLUE_VMA_INCLUDE_DIR=${GATE_VMA_INCLUDE_DIR:-${HOME}/dev/metal360-deps/rexglue-sdk/thirdparty/vulkan-memory-allocator/include}" -DREXGLUE_USE_METAL=ON -DREXGLUE_ENABLE_TRACY=ON -DREXGLUE_ENABLE_PERF_COUNTERS=ON \
      -DREXGLUE_RECOMP_DEBUG_INFO=line-tables-only -DREXGLUE_BUILD_HOST_TOOLS=OFF -DREXGLUE_BUILD_TESTS=OFF \
      "-DREXGLUE_OUTPUT_DIR=$B/sdk-out" "-DREXSDK_DIR=$SDK" -DBO2ZM_BUILD_ID=mac-arm64-gate \
      "-DCMAKE_MAKE_PROGRAM=$NINJA" ) > "$OUT/configure.log" 2>&1 \
    || verdict bo2 FAIL "configure failed: $(grep -m1 -E 'CMake Error|FATAL' "$OUT/configure.log" | cut -c1-160) ($OUT/configure.log)"
  # Generated code is frozen in inputs/: make the codegen custom command a no-op so the build never reruns it.
  [ -f "$OUT/src/games/bo2/generated/default_mp/sources.cmake" ] && python3 -I "$GATE_DIR/nocodegen.py" "$B" >> "$OUT/configure.log" 2>&1
fi
# No frozen generated code: run codegen first, then reconfigure so the build sees the generated sources.
if [ ! -f "$OUT/src/games/bo2/generated/default_mp/sources.cmake" ] || [ -n "${GATE_CODEGEN_FORCE:-}" ]; then
  log "codegen (bo2)"
  "$BQ" -- cmake --build "$B" --target bo2zm_codegen > "$OUT/codegen.log" 2>&1 \
    || verdict bo2 FAIL "codegen failed ($OUT/codegen.log)"
  [ -d "${GATE_BO2_TOOLS:-}" ] && rsync -a "$GATE_BO2_TOOLS/" "$OUT/src/tools/"  # the fork's own tools (v0.11-aware localize.py)
  # The fork's fix-up passes (tools/codegen.sh steps 2-5), each on this gate copy.
  for step in "setjmp_locals.py --fix" "read_before_write.py" "direct_calls.py" "localize.py" "guest_barriers.py"; do
    ( cd "$OUT/src" && set -- $step; script="$1"; shift; python3 -I "tools/$script" "$@" ) >> "$OUT/codegen.log" 2>&1 \
      || verdict bo2 FAIL "codegen fix-up '$step' failed ($OUT/codegen.log)"
  done
  ( cd "$OUT/src" && cmake -S games/bo2 -B "$B" ) >> "$OUT/configure.log" 2>&1
fi
T1=$(date +%s); log "build"
"$BQ" -- cmake --build "$B" > "$OUT/build.log" 2>&1 \
  || verdict bo2 FAIL "build failed: $(grep -m1 -E 'error:|FAILED:' "$OUT/build.log" | cut -c1-200) ($OUT/build.log)"
T2=$(date +%s); log "build done in $((T2 - T1)) s"
rm -rf "$APP"
python3 -I "$OUT/src/tools/mac/pack_app.py" --build "$B" --lib-dir "$B/sdk-out" \
  --shaders ${HOME}/Games/Xbox360/bo2-build/shaders --data ${HOME}/Games/Xbox360/bo2-build/data \
  --data-mode external --data-path ${HOME}/Games/Xbox360/bo2-build/data \
  --name "BO2 Zombies" --out "$APP" > "$OUT/package.log" 2>&1 \
  || verdict bo2 FAIL "packaging failed ($OUT/package.log)"
log "app $APP"

solo=(--solo --timing); [ "${GATE_SOLO:-1}" = 1 ] || solo=(--no-solo)
envs=(--env SDL_HIDAPI_LIBUSB=0 --env SDL_JOYSTICK_HIDAPI=0 --env REX_AUDIO_MUTE=true --env REX_APU_MUTE=true --env REX_UI_SDL_START_MINIMIZED=true)
# v0.11 SIGBUSes in the guest main thread when title.update_root holds default_mp.xexp (metal-port REPORT, 01:53):
# point it at a folder with only common_patch_mp.ff until the lead fixes the xexp path (GATE_BO2_UPDATE_ROOT="" to skip).
upd="${GATE_BO2_UPDATE_ROOT-$V011_WORK/upd-all}"
if [ -n "$upd" ]; then envs+=(--env "REX_TITLE_UPDATE_ROOT=$upd"); log "update root $upd (no .xexp; all other update files)"; fi
rm -rf "$OUT/scene" "$OUT/smoke"
# v0.11: the fork test pad is the SDK script pad driver; it reads the scene route runq writes (4 players need 4 pads).
padenv=(--env REX_HID_DRIVERS=sdl3,script --env "REX_HID_SCRIPT_FILE=$OUT/scene/scene.route")
s1=$("$RQ" submit --app "$APP" --scene "$RUNQ_BIN/scenes/town4_fence_pistol.json" --renderer metal --class proof \
     --owner metal360gate "${solo[@]}" "${envs[@]}" "${padenv[@]}" --name gate-bo2-scene --out "$OUT/scene") \
  || verdict bo2 FAIL "runq submit (scene) failed"
s2=$("$RQ" submit --app "$APP" --route "$RUNQ_BIN/routes/smoke.route" --class proof --owner metal360gate \
     "${envs[@]}" --name gate-bo2-smoke --out "$OUT/smoke") \
  || verdict bo2 FAIL "runq submit (smoke) failed"
id1=$(echo "$s1" | awk '{print $2}'); id2=$(echo "$s2" | awk '{print $2}')
log "runq jobs: scene $id1, smoke $id2"
# MUTE GUARD: each game run must log "audio muted" within 10 s of its first log line, or it is killed and the gate fails.
mute_guard() {  # <runq id> <out dir>
  local id="$1" dir="$2" first="" t=0
  while [ $t -lt 1800 ]; do
    sleep 1; t=$((t + 1))
    [ -e "$dir/result.json" ] && return 0
    local logs; logs=$(find "$dir" -name '*.log' -size +0 -not -name runq.log 2>/dev/null | head -20)
    [ -n "$logs" ] || continue
    [ -n "$first" ] || first=$t
    if grep -qs "audio muted" $logs "$dir"/run/stdout.txt 2>/dev/null; then return 0; fi
    if [ $((t - first)) -ge 10 ]; then
      echo "NOT MUTED: no 'audio muted' line within 10 s ($dir), killing" | tee "$dir/NOT_MUTED" >> "$OUT/gate.log"
      "$RQ" cancel "$id" >> "$OUT/gate.log" 2>&1
      pkill -9 -f "$dir" 2>/dev/null
      return 1
    fi
  done
}
mute_guard "$id1" "$OUT/scene" & g1=$!
mute_guard "$id2" "$OUT/smoke" & g2=$!
"$RQ" wait "$id1" "$id2" >> "$OUT/gate.log" 2>&1
T3=$(date +%s)
kill $g1 $g2 2>/dev/null
for d in scene smoke; do
  if [ -e "$OUT/$d/NOT_MUTED" ] || ! grep -rqs "audio muted" "$OUT/$d" 2>/dev/null; then verdict bo2 FAIL "NOT MUTED: no 'audio muted' line in the $d run"; fi
done

python3 -I - "$OUT" "$id1" "$id2" "$((T2 - T1))" "$((T3 - T2))" "$((T3 - T0))" <<'EOF' > "$OUT/verdict.json"
import json, sys, os
out, id1, id2, build_s, run_s, total_s = sys.argv[1:7]
def load(p):
    try: return json.load(open(p))
    except Exception: return None
done = os.path.expanduser('~/Games/Xbox360/bo2-build/runq/done')
sc = load(f'{out}/scene/scene_result.json') or {}
d = sc.get('diff') or {}
v = sc.get('verdict', 'FAIL-no-result')
if v == 'PASS' and d.get('verdict') == 'NO_GOLDEN':
    v = 'NO_GOLDEN'
worst = ' '.join(f'v{i + 1}:' + ','.join(f'{k}={x}' for k, x in w.items()) for i, w in enumerate(d.get('worst_by_view') or []))
sj = load(f'{done}/{id1}.json') or {}
mj = load(f'{done}/{id2}.json') or load(f'{out}/smoke/result.json') or {}
fps = (mj.get('fps') or {})
r = dict(scene_verdict=v, scene_boot_test_exit=sc.get('boot_test_exit'), scene_fail_log_hits=sc.get('fail_log_hits'),
         scene_missing_pass_log=sc.get('missing_pass_log'), scene_worst=worst, scene_wall_s=sj.get('wall_s'),
         smoke_exit=mj.get('exit'), smoke_fps_avg=fps.get('fps_avg'), smoke_fps_1pct_low=fps.get('fps_1pct_low'),
         smoke_wall_s=mj.get('wall_s'), smoke_full_speed=(mj.get('conditions') or {}).get('full_speed'),
         scene_job=id1, smoke_job=id2, build_s=int(build_s), run_s=int(run_s), total_s=int(total_s))
r['pass'] = v in ('PASS', 'XPASS') and r['smoke_exit'] == 0
print(json.dumps(r, indent=1))
EOF
get() { python3 -I -c 'import json,sys; v=json.load(open(sys.argv[1])).get(sys.argv[2]); print("" if v is None else v)' "$OUT/verdict.json" "$1"; }
sv=$(get scene_verdict); se=$(get smoke_exit); sf=$(get smoke_fps_avg); sw=$(get scene_worst)
cv=$(control_field bo2 scene_verdict); ce=$(control_field bo2 smoke_exit); cf=$(control_field bo2 smoke_fps_avg)
det="scene town4_fence_pistol=$sv${sw:+ ($sw)}, smoke exit=$se fps=$sf"
[ -n "$cv" ] && det="$det; control: scene=$cv, smoke exit=$ce fps=$cf"
[ -e "$OUT/online-shim" ] && det="$det; INTERNET PLAY, SYSTEM LINK CHEAT SYNC, TEXT INPUT BUILT OFF"
det="$det; build $(get build_s) s, runs $(get run_s) s; $OUT"
[ "$(get pass)" = True ] && verdict bo2 PASS "$det" || verdict bo2 FAIL "$det"

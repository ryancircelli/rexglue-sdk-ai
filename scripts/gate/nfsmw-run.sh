#!/bin/bash
# SPDX-License-Identifier: 0BSD
# nfsmw-run.sh <exe> <out> <seconds>: one muted, minimized NFSMW run on the v0.11 engine (called through runq).
# v0.11 flags: --window_start_minimized (alias of ui.sdl.start_minimized), --hid.drivers=sdl3,script and
# --hid.script.file=<route> arrive through NFSMW_EXTRA_ARGS. The engine writes its Metal frame log to ./logs, so
# the run starts in <out> (v0.10 wrote it next to the log file).
set -uo pipefail
exe="$1"; out="$2"; duration="${3:-300}"
mkdir -p "$out/support" "$out/logs" "$out/shots"
# NFSMW_SEED: a profile dir (saved career) copied into the run's user data first.
[ -n "${NFSMW_SEED:-}" ] && cp -R "$NFSMW_SEED/." "$out/support/"
cd "$out" || exit 2
env REX_AUDIO_MUTE=true REX_APU_MUTE=true REX_UI_SDL_START_MINIMIZED=true REX_LOG_LEVEL=${NFSMW_LOG_LEVEL:-info} \
    SDL_WINDOW_ACTIVATE_WHEN_SHOWN=0 SDL_WINDOW_ACTIVATE_WHEN_RAISED=0 SDL_HINT_MAC_BACKGROUND_APP=1 \
    MVK_CONFIG_FAST_MATH_ENABLED=0 \
    "$exe" ${NFSMW_EXTRA_ARGS:-} --window_start_minimized=true --user_data_root="$out/support" --log_file="$out/logs/nfsmw.log" \
    >"$out/stdout.txt" 2>&1 &
pid=$!
echo "pid $pid, ${duration}s"
# MUTE GUARD: the v0.11 audio system logs "audio muted" when its device opens; without it within 10 s, kill the run.
muted=0
for _ in $(seq 1 100); do
  if grep -qs "audio muted" "$out/logs/nfsmw.log" "$out/stdout.txt"; then muted=1; break; fi
  kill -0 "$pid" 2>/dev/null || break
  sleep 0.1
done
if [ "$muted" != 1 ]; then
  kill -9 "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
  echo "NOT MUTED: no 'audio muted' line within 10 s, run killed" | tee "$out/run-status.txt"
  exit 4
fi
crashed=0
for ((i = 0; i < duration; i++)); do
  sleep 1
  if ! kill -0 "$pid" 2>/dev/null; then
    wait "$pid"; gs=$?
    echo "the game exited by itself at ${i}s with status $gs"
    echo "exited $i $gs" > "$out/run-status.txt"
    [ "$gs" != 0 ] && crashed=1
    break
  fi
done
if kill -0 "$pid" 2>/dev/null; then
  echo "alive $duration" > "$out/run-status.txt"
  kill "$pid" 2>/dev/null
  for _ in 1 2 3 4 5; do kill -0 "$pid" 2>/dev/null || break; sleep 1; done
  kill -9 "$pid" 2>/dev/null
  wait "$pid" 2>/dev/null
fi
cp "$out/logs/nfsmw.log" "$out/game.log" 2>/dev/null || true
exit "$crashed"

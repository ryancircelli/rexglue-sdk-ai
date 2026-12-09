#!/bin/sh
# SPDX-License-Identifier: 0BSD
# Self-test of the combined (one runq job) form; no game, no GPU, ~10 s.
# A stand-in runq runs the inner command (or drops it), a stand-in rexgpu-replay fails every trace.
set -e
D=$(cd "$(dirname "$0")" && pwd); T=$(mktemp -d /tmp/bo2/replay-gate-selftest.XXXX 2>/dev/null || mktemp -d)
mkdir -p "$T/build" "$T/gate/traces"
# stand-in replay logs its args (v0.11 replay loads the module dylibs beside it, no --plugin)
printf '#!/bin/sh\necho "$@" >> "$(dirname "$0")/args"; echo stand-in >&2; exit 7\n' > "$T/build/rexgpu-replay"; chmod +x "$T/build/rexgpu-replay"
# runq stand-in: run everything after "--"; DROP=1 runs nothing (job died before any trace)
cat > "$T/runq" <<'R'
#!/bin/sh
while [ "$1" != "--" ]; do shift; done; shift
[ -n "$DROP" ] && exit 1
"$@" > /dev/null 2>&1
R
chmod +x "$T/runq"
export REPLAY_GATE_DIR="$T/gate" REPLAY_GATE_RUNQ="$T/runq"
o=$("$D/replay-gate" check "$T/build" --only bo2-menu-2633,nfsmw-menu --run-dir "$T/r1" || true)
echo "$o" | grep -q 'FAIL .*bo2-menu-2633 .*replay rc=7' && echo "$o" | grep -q 'FAIL .*nfsmw-menu .*replay rc=7' \
  && [ "$(wc -l < "$T/r1/results.jsonl")" -eq 2 ] || { echo "$o"; echo "selftest FAIL: per-trace lines from one job"; exit 1; }
o=$(DROP=1 "$D/replay-gate" check "$T/build" --only bo2-menu-2633,nfsmw-menu --run-dir "$T/r2" || true)
[ "$(echo "$o" | grep -c 'combined runq job ended before')" -eq 2 ] || { echo "$o"; echo "selftest FAIL: dead job lists each trace"; exit 1; }
echo "$o" | grep -q 'RESULT: FAIL' || { echo "selftest FAIL: dead job must FAIL"; exit 1; }
# inside a runq job (RUNQ_JOB set): replays inline, never submits (DROP=1 would make a submit FAIL every trace)
o=$(RUNQ_JOB=test DROP=1 "$D/replay-gate" check "$T/build" --only bo2-menu-2633 --run-dir "$T/r3" 2>&1 || true)
echo "$o" | grep -q 'replaying inline' && echo "$o" | grep -q 'FAIL .*bo2-menu-2633 .*replay rc=7' || { echo "$o"; echo "selftest FAIL: inline inside a job"; exit 1; }
rm -rf "$T"; echo "selftest PASS"

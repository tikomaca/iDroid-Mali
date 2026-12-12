#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

# drag.sh [home|settings|flick|ends]: drags between Home Screen pages (or scrolls Settings; flick:
# flings the pages, a tenth of a second each way with the finger off in between; ends: flings
# three times one way and three times back, past the last page and the first) and prints
# what ikernel logged of its swaps meanwhile (--log frames), the frames SurfaceFlinger put on
# the glass for the panel's layer, and the GPU's clock and load.
# The drags go through Android's own input, as a finger's do: only then does this vendor's
# SurfaceFlinger refresh above 60 Hz. That takes root (`su`; adb's shell may not inject
# input on this phone). The swipes' coordinates are for a 1220 x 2656 screen, the Settings
# icon's place for the Home Screen as a new Data volume lays it out.
# IDROID_TARGET (scripts/device.sh) says whose system: the log read is that one's (app: the
# app's files/ikernel.log, which has the swaps when files/ikernel.args says `--log` and
# `frames`, as after boot-wait.sh).
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/../env.sh"
gpu_target
P=$REPO/scripts/panel.sh
OUT=$GPU_OUT
mkdir -p "$OUT"
# The swipes go to whatever is in front: only when that is the panel (the phone's owner
# may have opened something else meanwhile).
if ! adb shell 'dumpsys activity activities | grep -a topResumedActivity' | grep -q 'dev.idroid.panel/'; then
  echo "drag.sh: the panel is not in front; nothing sent" >&2
  exit 1
fi
bash "$P" wake sleep 1 swipe 0.5 0.995 0.5 0.35 0.2 sleep 2 key home sleep 1.5 > /dev/null 2>&1
if [ "${1:-home}" = settings ]; then
  bash "$P" tap 0.615 0.69 sleep 3 > /dev/null 2>&1
  SW='for i in 1 2 3 4; do input swipe 610 1900 610 800 500; input swipe 610 800 610 1900 500; done'
elif [ "${1:-home}" = flick ]; then
  SW='for i in 1 2 3 4; do input swipe 900 1328 300 1328 100; sleep 0.35; input swipe 300 1328 900 1328 100; sleep 0.35; done'
elif [ "${1:-home}" = ends ]; then
  SW='for i in 1 2 3; do input swipe 900 1328 300 1328 100; sleep 0.6; done; for i in 1 2 3 4; do input swipe 300 1328 900 1328 100; sleep 0.6; done'
else
  SW='for i in 1 2 3 4; do input swipe 1037 1328 183 1328 500; input swipe 183 1328 1037 1328 500; done'
fi
L=$(adb shell "dumpsys SurfaceFlinger --list | grep -a -o 'iDroid panel#[0-9]*' | head -1")
n0=$(dsh "grep -a -c 'frames:' $IOS_LOG")
adb shell "dumpsys SurfaceFlinger --latency-clear '$L'" > /dev/null
(adb shell "su -c '$SW'" > /dev/null 2>&1 &)
adb shell 'su -c "i=0; while [ \$i -lt 20 ]; do echo \$(cat /sys/class/kgsl/kgsl-3d0/gpuclk) \$(cat /sys/class/kgsl/kgsl-3d0/gpubusy); sleep 0.2; i=\$((i+1)); done"' | awk 'NF==3{printf "%d/%d%% ", $1/1000000, ($3>0? 100*$2/$3 : 0)} END{print ""}'
adb shell "dumpsys SurfaceFlinger --latency '$L'" > "$OUT/latency.txt"
dsh "grep -a 'frames:' $IOS_LOG | tail -n +$((n0+1)) | cut -c1-${WIDTH:-100}"
python3 - "$OUT/latency.txt" <<'PY'
import sys, statistics
rows=[l.split() for l in open(sys.argv[1]).read().splitlines()[1:] if len(l.split())==3]
t=sorted(int(r[1]) for r in rows if 0 < int(r[1]) < (1<<62))
if len(t) < 2: print("glass: no frames"); sys.exit()
gaps=[(b-a)/1e6 for a,b in zip(t,t[1:])]
run=[g for g in gaps if g < 100]
b={}
for g in run: b[round(g/8.333)]=b.get(round(g/8.333),0)+1
print(f"glass (last {len(t)} frames): median gap {statistics.median(run):.1f} ms, {1000*len(run)/sum(run):.0f}/s; gaps in refreshes of 8.3 ms:", ", ".join(f"{k}x:{v}" for k,v in sorted(b.items())))
PY
[ "${1:-home}" = settings ] && bash "$P" key home > /dev/null 2>&1
true

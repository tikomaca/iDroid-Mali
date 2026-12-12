#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

# cpu.sh [SECONDS]: how much CPU the system's processes (ikernel's and the host) used over
# SECONDS (5), by program, with the programs started meanwhile; the whole phone's; and how far
# the phone holds its processors' clocks down (it does when warm). A system just booted is
# busy for minutes: frame rates are worth measuring once this shows it quiet.
# IDROID_TARGET (scripts/device.sh) says whose system: the app's processes are seen as the
# app's user alone.
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/../env.sh"
gpu_target
S=${1:-5}
# The whole phone's counters are adb's shell user's to read, the system's processes their
# owner's: the two at once.
WHOLE=$(mktemp)
adb shell "head -1 /proc/stat; sleep $S; head -1 /proc/stat" > "$WHOLE" &
dsh "snap() { for p in \$(pidof ikernel libikernel.so) \$(pidof gpu-host libgpuhost.so); do echo \"\$p \$(cut -d' ' -f14,15 /proc/\$p/stat 2>/dev/null) \$(cat /proc/\$p/comm 2>/dev/null)\"; done; }; snap; echo ====; sleep $S; snap" 2>/dev/null > "$WHOLE.snap"
wait
python3 - "$WHOLE" "$WHOLE.snap" <<PY
import sys,collections
a,b=open(sys.argv[2]).read().split('====')
m=open(sys.argv[1]).read()
def rows(t): return {l.split()[0]:(int(l.split()[1])+int(l.split()[2]),l.split()[3]) for l in t.strip().splitlines() if len(l.split())==4}
A,B=rows(a),rows(b)
S=$S
use=collections.Counter(); new=collections.Counter()
for p,(t,n) in B.items():
    if p in A: use[n]+=t-A[p][0]
    else: use[n]+=t; new[n]+=1
gone=collections.Counter(n for p,(t,n) in A.items() if p not in B)
tot=sum(use.values())
print('the system: %.0f%% of one CPU over %d s, %d processes'%(tot/S,S,len(B)))
for n,t in use.most_common(8):
    if t: print('  %4.0f%%  %s%s'%(t/S,n,' (%d started)'%new[n] if new[n] else ''))
if new: print('  started:',', '.join('%s x%d'%(n,k) for n,k in new.most_common(12)))
t=[l.split() for l in m.strip().splitlines()]
d=[int(y)-int(x) for x,y in zip(t[0][1:8],t[1][1:8])]
print('the whole phone: %.0f%% of one CPU'%((sum(d)-d[3]-d[4])/S))
PY
rm -f "$WHOLE" "$WHOLE.snap"
adb shell 'echo "cpu0 max $(($(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq)/1000)) of $(($(cat /sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq)/1000)) MHz, cpu6 max $(($(cat /sys/devices/system/cpu/cpu6/cpufreq/scaling_max_freq)/1000)) of $(($(cat /sys/devices/system/cpu/cpu6/cpufreq/cpuinfo_max_freq)/1000)) MHz; battery $(dumpsys battery | grep -a temperature | tr -dc 0-9) (tenths of a degree)"'

# SPDX-License-Identifier: GPL-3.0-or-later

# On the device: the triangle test killed at seven points of its run, then one run to its end:
# the host outlives each and closes what the killed ones held.
#   scripts/test-gpu.sh --script gpu/tests/kill.sh
# (which gives T, IK, HOST, ROOT, SOCKET, host_start and host_stop, and the test programs)
host_start
mkdir -p s1 s2
for d in 0.01 0.02 0.03 0.04 0.05 0.06 0.08; do
  $IK --root $ROOT --scratch $T/s1 --panel-port 0 --gpu $SOCKET /usr/local/bin/metaltri > g1.log 2>&1 &
  k=$!; sleep $d; kill -9 $k 2>/dev/null && r=killed || r=finished; wait $k 2>/dev/null
  echo "after $d s: $r, $(grep -c '^metaltri' g1.log) lines of output"
done
sleep 2
$IK --root $ROOT --scratch $T/s2 --panel-port 0 --gpu $SOCKET /usr/local/bin/metaltri > g2.log 2>&1; echo "afterwards: exit $? done $(grep -c '^done$' g2.log)"
sleep 1
echo "opened $(grep -c 'opened' test-host.log), contexts $(grep -c 'context .* at unit' test-host.log), closed $(grep -c 'context .* closed' test-host.log), gone $(grep -c ' gone' test-host.log)"
grep 'gpu-host' test-host.log | grep -Ev 'opened|gone|at unit|closed \(' | tail -12
kill -0 $H 2>/dev/null && echo "host alive" || echo "HOST DIED"
host_stop

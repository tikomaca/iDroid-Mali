# SPDX-License-Identifier: GPL-3.0-or-later

# On the device: the triangle test three times in a row, four at once, one killed in flight
# and one after it, against one host.
#   scripts/test-gpu.sh --script gpu/tests/stress.sh
# (which gives T, IK, HOST, ROOT, SOCKET, host_start and host_stop, and the test programs)
# (No bare `wait` in these scripts: it would wait for the host too.)
host_start
run() { $IK --root $ROOT --scratch $T/s$1 --panel-port 0 --gpu $SOCKET /usr/local/bin/metaltri > g$1.log 2>&1; echo "run $1: exit $? $(grep -c '^done$' g$1.log)"; }
mkdir -p s1 s2 s3 s4
# three in a row
run 1; run 1; run 1
# four at once
run 1 & p1=$!; run 2 & p2=$!; run 3 & p3=$!; run 4 & p4=$!; wait $p1 $p2 $p3 $p4
# one killed in flight
$IK --root $ROOT --scratch $T/s1 --panel-port 0 --gpu $SOCKET /usr/local/bin/metaltri > g1.log 2>&1 &
k=$!; sleep 0.04; kill -9 $k 2>/dev/null; wait $k 2>/dev/null; echo "killed one in flight"
sleep 1.5
run 2
sleep 1
echo "contexts closed: $(grep -c 'context .* closed' test-host.log)"
grep 'gpu-host' test-host.log | tail -8
host_stop

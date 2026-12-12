# SPDX-License-Identifier: GPL-3.0-or-later

# On the device: ikernel's own guest tests with and without a GPU's host beside them, and the
# Metal device test with no GPU and with the record.
#   scripts/test-gpu.sh --script gpu/tests/regress.sh
# (which gives T, IK, HOST, ROOT, SOCKET, host_start and host_stop, and the test programs)
host_start
mkdir -p s1
for t in foundation spawn fork xpcreply xpcburst workloops killed mementry portchurn; do
  for g in "" "--gpu $SOCKET"; do
    $IK --root $ROOT --scratch $T/s1 --panel-port 0 $g /usr/local/bin/$t > r.log 2>&1
    if grep -q '^done$' r.log; then echo "ok      $t ${g:+(gpu)}"; else echo "FAILED  $t ${g:+(gpu)}"; tail -3 r.log; fi
  done
done
$IK --root $ROOT --scratch $T/s1 --panel-port 0 /usr/local/bin/metaldev > r.log 2>&1; echo "metaldev without a GPU: exit $? ($(grep -h '^metaldev' r.log | tail -1))"
$IK --root $ROOT --scratch $T/s1 --panel-port 0 --gpu-record $T/adreno840.igdv /usr/local/bin/metaldev > r.log 2>&1; echo "metaldev with the record: exit $? ($(grep -h '^metaldev' r.log | head -1))"
host_stop

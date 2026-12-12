#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

# Runs the library's own tests, built for Android, on a device, one process per test (as
# nextest runs them).
#   gpu/tests/lib-tests.sh SERIAL BUILD_JSON OUT_DIR [JOBS] [ONLY_BINARY_PREFIX]
# BUILD_JSON is the output of the test build, in the reims-vgpu working copy after
# `. gpu/env.sh`:
#   cargo test --no-run --target aarch64-linux-android -p reims-vgpu-vulkan \
#     -p reims-vgpu-graphics -p reims-vgpu -p reims-vgpu-c -p reims-vgpu-window \
#     --features reims-vgpu-vulkan/testkit,reims-vgpu/testkit,reims-vgpu/vulkan,reims-vgpu-c/vulkan \
#     --message-format=json-render-diagnostics > build.json
set -eu
SERIAL=$1; JSON=$2; OUT=$3; JOBS=${4:-4}; ONLY=${5:-}
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/../env.sh"
D=${DEVICE_DIR:-/data/local/tmp/idroid-gpu-libtests}
A="adb -s $SERIAL"
mkdir -p "$OUT"
$A shell "mkdir -p $D/bin $D/src $D/run"
$A push "$HERE/lib-tests-device.sh" "$D/run-list.sh" > /dev/null
# The sources the tests read at run time (CARGO_MANIFEST_DIR): the crates and the tests' shaders.
tar -C "$RVG" -cf - crates tests | $A shell "tar -C $D/src -xf -"
python3 -I - "$JSON" > "$OUT/binaries.txt" <<'PY'
import json, sys
for line in open(sys.argv[1]):
    line = line.strip()
    if not line.startswith("{"):
        continue
    m = json.loads(line)
    if m.get("reason") == "compiler-artifact" and m.get("executable") and m["profile"]["test"]:
        crate = m["manifest_path"].rsplit("/", 2)[-2]
        print(m["executable"], crate, m["target"]["name"], m["target"]["kind"][0])
PY
# Every adb call in the loop reads /dev/null: one that read the list (adb shell does) would end
# it after the first binary.
while read -r exe crate target kind; do
    id="$crate-$target-$kind"
    case "$id" in "$ONLY"*) ;; *) continue ;; esac
    run="$OUT/$id"
    mkdir -p "$run"
    $A push "$exe" "$D/bin/$id" > /dev/null < /dev/null
    $A shell "chmod 755 $D/bin/$id" < /dev/null
    $A shell "cd $D/src/crates/$crate && $D/bin/$id --list --format terse" < /dev/null \
        | tr -d '\r' | sed -n 's/: test$//p' | sort > "$run/all.txt"
    $A shell "cd $D/src/crates/$crate && $D/bin/$id --list --format terse --ignored" < /dev/null \
        | tr -d '\r' | sed -n 's/: test$//p' | sort > "$run/ignored.txt"
    comm -23 "$run/all.txt" "$run/ignored.txt" > "$run/list.txt"
    total=$(wc -l < "$run/list.txt" | tr -d ' ')
    echo "$id: $total tests ($(wc -l < "$run/ignored.txt" | tr -d ' ') ignored)"
    [ "$total" -gt 0 ] || continue
    $A shell "rm -rf $D/run/$id && mkdir -p $D/run/$id" < /dev/null
    # JOBS lists, each run by a loop of its own on the device.
    for j in $(seq 0 $((JOBS - 1))); do
        awk -v j="$j" -v n="$JOBS" 'NR % n == j' "$run/list.txt" > "$run/list.$j.txt"
        $A push "$run/list.$j.txt" "$D/run/$id/list.$j.txt" > /dev/null < /dev/null
        $A shell "nohup sh $D/run-list.sh $D/bin/$id $D/src/crates/$crate $D/run/$id/list.$j.txt $D/run/$id/out.$j > /dev/null 2>&1 &" < /dev/null
    done
    while [ "$($A shell "ls $D/run/$id/out.*/finished 2>/dev/null | wc -l" < /dev/null | tr -d '\r ')" -lt "$JOBS" ]; do
        sleep 5
    done
    $A shell "cat $D/run/$id/out.*/results.txt" < /dev/null | tr -d '\r' > "$run/results.txt"
    rm -rf "$run/logs"; mkdir -p "$run/logs"
    $A exec-out "cd $D/run/$id && tar -cf - out.*/logs" < /dev/null | tar -C "$run/logs" -xf - 2> /dev/null || true
    pass=$(grep -c '^0 ' "$run/results.txt" || true)
    echo "$id: $pass of $total passed"
done < "$OUT/binaries.txt"

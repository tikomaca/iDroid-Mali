#!/bin/bash
# Check gpu/env.sh and scripts/build-gpu.sh:
#   - on a POSIX host the NDK compilers keep their extensionless names, and neither gains
#     a .cmd; on a Windows host both take their .cmd wrappers;
#   - sourcing gpu/env.sh alone does not fail when the working copies are not there yet
#     (gpu-sources.sh sources it before it makes them);
#   - gpu_check_m2v fails when the metal2vulkan working copy is under another name, with a
#     message that names the directory and says what Cargo does with it, and passes when it
#     is under the expected name.
# IDROID_HOST_OS stands in for the host's `uname -s` where a test cannot change it.
set -u
# the repository root, two levels up from gpu/tests/
cd "$(dirname "$0")/../.."

fail=0
ok()  { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fail=$((fail+1)); }

root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT

env_of() { # $1 = host os, $2 = GPU_SRC
    IDROID_HOST_OS="$1" IDROID_GPU_SRC="$2" ANDROID_NDK=/opt/ndk \
        bash -c '. ./gpu/env.sh >/dev/null 2>&1 || exit 1
               echo "LINKER=$CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER"
               echo "CXX=$CXX_aarch64_linux_android"' 2>/dev/null
}

echo "=== POSIX host (Linux) ==="
mkdir -p "$root/posix/metal2vulkan" "$root/posix/reims-vgpu"
out=$(env_of Linux "$root/posix")
echo "$out" | grep -qE 'aarch64-linux-android33-clang$' \
    && ok "linker is the extensionless name" || { bad "linker"; echo "  $out"; }
echo "$out" | grep -qE 'aarch64-linux-android33-clang\+\+$' \
    && ok "cxx is the extensionless name" || { bad "cxx"; echo "  $out"; }
echo "$out" | grep -q '\.cmd' \
    && bad "no .cmd on a POSIX host" || ok "no .cmd on a POSIX host"

echo "=== Windows host (MINGW64_NT-10.0) ==="
mkdir -p "$root/win/metal2vulkan" "$root/win/reims-vgpu"
out=$(env_of MINGW64_NT-10.0 "$root/win")
echo "$out" | grep -qE 'aarch64-linux-android33-clang\.cmd$' \
    && ok "linker is the .cmd wrapper" || { bad "linker"; echo "  $out"; }
echo "$out" | grep -qE 'aarch64-linux-android33-clang\+\+\.cmd$' \
    && ok "cxx is the .cmd wrapper" || { bad "cxx"; echo "  $out"; }

echo "=== sourcing gpu/env.sh without the working copies does not fail ==="
mkdir -p "$root/empty"
IDROID_HOST_OS=Linux IDROID_GPU_SRC="$root/empty" ANDROID_NDK=/opt/ndk \
    bash -c '. ./gpu/env.sh' >/dev/null 2>&1 \
    && ok "env.sh sources with no working copies" \
    || bad "env.sh must source with no working copies (gpu-sources.sh sources it first)"

echo "=== gpu_check_m2v on a working copy under another name ==="
mkdir -p "$root/wrong/metal2vulkan-orig" "$root/wrong/reims-vgpu"
msg=$(IDROID_HOST_OS=Linux IDROID_GPU_SRC="$root/wrong" ANDROID_NDK=/opt/ndk \
      bash -c '. ./gpu/env.sh; gpu_check_m2v' 2>&1)
rc=$?
[ "$rc" -ne 0 ] && ok "gpu_check_m2v fails" || bad "gpu_check_m2v should fail (rc=$rc)"
echo "$msg" | grep -q 'metal2vulkan' && ok "the message names the directory" \
    || { bad "the message"; echo "  $msg"; }
echo "$msg" | grep -q 'Cargo' && ok "the message says what Cargo does" \
    || { bad "the message mentions Cargo"; echo "  $msg"; }

echo "=== gpu_check_m2v on a working copy under the expected name ==="
mkdir -p "$root/right/metal2vulkan" "$root/right/reims-vgpu"
IDROID_HOST_OS=Linux IDROID_GPU_SRC="$root/right" ANDROID_NDK=/opt/ndk \
    bash -c '. ./gpu/env.sh; gpu_check_m2v' >/dev/null 2>&1 \
    && ok "gpu_check_m2v passes" || bad "gpu_check_m2v should pass"

echo "=== scripts/build-gpu.sh calls gpu_check_m2v before it builds ==="
grep -q 'gpu_check_m2v' scripts/build-gpu.sh \
    && ok "build-gpu.sh checks" || bad "build-gpu.sh does not check"
grep -A8 '^build_lib()' scripts/build-gpu.sh | grep -q 'gpu_check_m2v' \
    && ok "the check is inside build_lib" || bad "the check is not inside build_lib"

echo
[ "$fail" -eq 0 ] && echo "all checks passed" || echo "$fail check(s) failed"
exit $fail

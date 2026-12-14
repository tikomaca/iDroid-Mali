# ARM Mali Bifrost/Valhall support via Mesa PanVK (`mali_kbase`)

Unrooted Vulkan hardware acceleration for ARM Mali Bifrost and Valhall GPUs
(such as **MediaTek Helio G99 / G100 / Mali-G57 MC2**) whose vendor Vulkan driver
is below `metal2vulkan-runtime`'s Vulkan 1.3 floor (e.g. Vulkan 1.1.177).

## How it works

1. **Mesa PanVK (`libvulkan_panfrost.so`) via `libadrenotools`:**
   When the device's vendor driver is refused, `Gpu.java` probes `libvulkan_panfrost.so`
   (tested with `JimVulkan/mali-panvk` `mali-panvk-27.0.0-devel-r10`, Mesa 27 over stock
   `/dev/mali0` `mali_kbase`) with `PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1` and `M2V_SMALL_FLOOR=1`
   (512-thread compute workgroups and optional `shaderOutputLayer`; `shaderOutputViewportIndex`
   is already optional in `metal2vulkan`'s floor).
2. **Driver identity check (`gpu/host/vulkan_shim.c`):**
   When `IDROID_VULKAN_DRIVER_NAME=libvulkan_panfrost.so`, `vulkan_shim.c` verifies
   `VkPhysicalDeviceDriverProperties::driverID == VK_DRIVER_ID_MESA_PANVK` in `vkCreateDevice`
   so a silent `libadrenotools` fallback to the vendor driver cannot enter the phone's
   small-floor PanVK path.
3. **Zero-copy MediaTek `AHardwareBuffer` display (`gpu/host/display_out.hpp`):**
   When running on PanVK, `DisplayOut` allocates linear uncompressed `AImageReader` buffers
   (`GPU_FRAMEBUFFER | GPU_SAMPLED_IMAGE | CPU_READ_OFTEN`, without `COMPOSER_OVERLAY`) and
   waits on PanVK's acquire fence (`poll` with `EINTR` retry; timed-out frames are returned
   via `AImage_deleteAsync` without publishing) before handing the buffer to the app,
   avoiding black frames on MediaTek SurfaceFlinger while keeping hardware AFBC enabled on
   internal offscreen render targets.
4. **Runtime tuning (`app/src/dev/idroid/panel/Gpu.java`):**
   - Keeps refresh rate at 60 Hz only when running under `M2V_SMALL_FLOOR=1` (e.g. 2-core
     Mali-G57); GPUs that pass the standard floor keep native high refresh rates (e.g. 120 Hz).
   - Enables Mesa's size-bounded disk shader cache (`MESA_SHADER_CACHE_DIR`, 512 MiB) and
     async submit thread (`MESA_VK_ENABLE_SUBMIT_THREAD=1`).

## PunkVI (the fork's own, on top of the upstream series)

1. **PunkVI 2.0/2.1 — caches that outlive a wipe, and a host a lost device cannot strand**
   (`gpu/patches/metal2vulkan` 0049-0051, `gpu/patches/reims-vgpu` 0028-0029): the pipeline
   cache lives in the app's files, written at an eighth's growth on a Mali; a lost device
   ends the host and the launcher's watchdog starts it again; the APK workflow tags the
   fork's base where git names no tag.
2. **PunkVI 2.2 — a Mali draws auto at 2x, keeps its glass**: the auto scale is 2x on a
   Mali; the Liquid Glass blur stays on PanVK; `PANVK_DEBUG=noafbc,nofwd`.
3. **PunkVI 2.4 — FSR1 between the host's frames and the panel's pixels**
   (`app/jni/upscale.c`): where the guest renders below the panel's own resolution, frames
   are upscaled into it by AMD's FSR1 (EASU, then RCAS) on the app's own GPU before the
   layer shows them. Off by default; off at the first failure. The port's arithmetic is
   AMD's own bit for bit: a numeric oracle (AMD's `ffx_fsr1` reference transcribed to C
   beside the port's GLSL, compared pixel by pixel on gradient, hard-corner and noise
   frames) matches every pixel, and it found — and the port fixed — three real defects:
   EASU read `gl_FragCoord`'s centre instead of the integer pixel (every subpixel sample
   shifted half an input step, the whole image with it), EASU went NaN on flat regions (a
   plain sky, a keyboard) where the neighbouring diffs' max is 0, and RCAS went NaN on a
   pure-white or pure-black ring — the plain white and black of the iOS UI. Where the
   reference approximates a reciprocal by a bit trick, the port spells the exact division:
   only sharper.

## Building

Follow the standard GPU build instructions in [gpu/README.md](../../gpu/README.md) to build the
GPU host and Metal bundle, and pass a prebuilt `libvulkan_panfrost.so` with its license notices
to `scripts/build-gpu.sh driver`:

```sh
scripts/build-gpu.sh lib bundle host
PANVK=/path/to/libvulkan_panfrost.so PANVK_NOTICES=/path/to/NOTICE.txt \
    scripts/build-gpu.sh driver
scripts/build.sh && scripts/build-apk.sh
```

# Hardware rendering

iOS draws with Metal. Here Metal's commands are carried out by the Android device's GPU
through Vulkan, with [reims-vgpu](https://github.com/steelbrain/reims-vgpu) (a
paravirtual Metal device made for macOS guests) doing both ends of it:

```
iOS process                          ikernel                    gpu-host (Android process)
  Metal                                the accelerator's          the device: libreims_vgpu.so
  reims-graphics.bundle  -- IOKit -->  user clients       --->    Metal's commands on Vulkan
  (the Metal driver)                   kernel/gpu.cpp     socket  (metal2vulkan), the display
```

- **The bundle** (`reims-graphics.bundle`) is reims-vgpu's guest Metal driver, built for
  iOS out of its tree and put into the root at `/System/Library/Extensions`. iOS's Metal
  loads it for the accelerator service ikernel's registry shows (`RgfxAccelerator`).
- **ikernel** carries the bundle's calls as they are (`kernel/gpu.cpp`, `gpu_link.h`) to
  the host over a socket (`--gpu SOCKET`), and maps the memory the host grants.
- **gpu-host** (`gpu/host`) holds the library's graphics device and does what the guest's
  kernel extension does on a Mac: the control ring, the region's blocks, contexts, shared
  events. It also shows the frames: each swap's surface is drawn into an AHardwareBuffer
  that goes to the app's layer (`kernel/display_link.h`), no copy on the way.

The app carries all of it and uses it by itself (below); `scripts/boot-gpu.sh` is the
same thing as adb's shell user, for development.

## What is where

| Path | What |
| --- | --- |
| `gpu/patches/` | this tree's changes to the two upstream sources, each against one commit, a series of patches for each, one change a patch: `reims-vgpu/` (the library's Android port, its Android window, the bundle's iOS changes) and `metal2vulkan/` (driver workarounds, the floor's optional features, the XR10 blends). `reims-vgpu/prepare.sh` runs `android-as-linux.py`, the mechanical first step of the port, on the pinned commit before the series: the patches hold only what was written by hand ([The patches](#the-patches)) |
| `gpu/sources.lock` | the upstream sources and the commit of each this tree is made against |
| `gpu/host/` | `gpu-host`, and `vulkan_shim.c`, the Vulkan loader of a host given `--driver` (Turnip through libadrenotools, [docs/gpu/adreno-740-turnip.md](../docs/gpu/adreno-740-turnip.md)) |
| `gpu/bundle/compat/` | what the iOS SDK lacks for the bundle's build: a few headers, and the link stub of the private IOGPU framework; `watch/`: two constants of Metal that watchOS's does not export, for the watch's bundle (the same objects linked once more and marked as watchOS's, `build/gpu/bundle-watch`, which `build-apk.sh` packs as `assets/gpu-watch`) |
| `gpu/record/` | `record-device.c` writes what a driver reads of a device before it opens a context; `adreno840.igdv` is that record of an Adreno 840 (ikernel `--gpu-record FILE` answers the bundle from it with no host: a device object and nothing drawn) |
| `gpu/tests/` | tests run on the device |
| `gpu/perf/` | frame rate measurement |
| `gpu/env.sh` | paths and the NDK's compilers, sourced by all of these |
| `docs/gpu/` | GPU engineering notes, root-cause investigations, and driver workaround references |
| `scripts/gpu-sources.sh`, `build-gpu.sh`, `boot-gpu.sh`, `test-gpu.sh`, `panel.sh` | below |

The sources themselves are not in this repository: `scripts/gpu-sources.sh` clones them
into `work/src` (ignored) at the commits the patches are against and applies the patches.
Work on them there, in commits; `scripts/gpu-sources.sh save` writes the commits back to
`gpu/patches`, which is what gets committed ([The patches](#the-patches)).

## Requirements

Besides the device and build requirements ([README.md](../README.md),
[docs/building.md](../docs/building.md)):

- a device whose Vulkan driver metal2vulkan's runtime accepts (it checks a floor of
  features as it starts). Tested on Adreno 840 (Qualcomm's driver, Vulkan 1.4.295,
  Android 16), ARM Mali-G715 (Google Pixel 9a / Tensor G4, driver `v1.r54p3`, Vulkan
  1.4.343), and ARM Mali-G2 Ultra NX MC12 (MediaTek MT6995 / Dimensity 9600 Pro, driver
  `v1.r56p0`, Android 17). A watch's system draws with less: where no driver's device is
  over the floor, the app starts its host once more under the small floor
  (`M2V_SMALL_FLOOR`; floor.rs, `small`: `shaderOutputLayer` not required, compute
  workgroups of 512), and the GPU then draws for the apps alone, the window server
  compositing on the CPU (`--gpu-not backboardd`, with fwprep's `idroid-restore-apps`).
  Tested on ARM Mali-G78 (Google Pixel 6 / Tensor, driver `v1.r54p3`), which a phone's
  system cannot use (it blends into `R32Float`);
- [rustup](https://rustup.rs). The reims-vgpu working copy names its toolchain (a dated
  nightly, installed on first use); that toolchain needs the Android target:
  `rustup target add aarch64-linux-android` run inside `work/src/reims-vgpu`.

The build needs no firmware: the private IOGPU framework the bundle links against is
`gpu/bundle/compat/IOGPU.framework/IOGPU.tbd`, a stub naming the one class it takes.

## In the app

`scripts/build-apk.sh` puts what `scripts/build-gpu.sh` built into the package: the host,
its library and the library's compile helper as native libraries (`libgpuhost.so`,
`libreims_vgpu.so`, `libreims_vgpu_compile.so`: programs named as libraries, the one way
an app may run a file, and without their debug information: 11 MB more in the package),
and the Metal bundle among the assets. Opening the app starts the host as a process of
the app, puts the bundle into the root, and boots iOS with the options
`scripts/boot-gpu.sh` gives it (`app/src/.../Gpu.java`). No adb, no other user, nothing
outside the app's sandbox; the frames reach the app's window through the same relay,
which here only connects.

Where the device's own driver is below the floor and the package carries Turnip
(`scripts/build-gpu.sh driver`: Mesa's driver for the Adreno 6xx and 7xx, libadrenotools'
hooks and `libidroid_vulkan.so`, which `build-apk.sh` packs as native libraries), the host
is started again with `--driver` on the package's library directory, and Turnip draws:
the Adreno 740's case ([docs/gpu/adreno-740-turnip.md](../docs/gpu/adreno-740-turnip.md)).
`files/gpu-driver` keeps which driver the last host took a device with, tried first at
the next boot while the package and the system are the same (an update of either tries the
device's own driver first again). The `driver` part needs Meson, Python's mako, packaging and pyyaml, flex,
bison, glslangValidator and CMake; `TURNIP=FILE` takes a `libvulkan_freedreno.so` built elsewhere,
with `TURNIP_NOTICES=FILE`, its notices (its Mesa, and the copyright notices and terms of what is
built into it).

Where the host does not start (no GPU the library takes, a package built without
`build/gpu`), the app boots iOS on the CPU as before. An empty file `no-gpu` in the
app's `files` directory does the same on purpose. The host's log is `files/gpu-host.log`.

```sh
scripts/gpu-sources.sh && scripts/build-gpu.sh && scripts/build.sh && scripts/build-apk.sh
scripts/demo.sh                 # installs the app and the firmware, and opens it
```

On a Mac with the command line tools and no Xcode, `scripts/build-gpu.sh lib host` has no Metal
compiler to run (`xcrun: unable to find utility "metal"`); `RVG_COMMITTED_METALLIBS=1` in its
environment takes the metallibs committed in the working copy instead, the path a Linux host always
takes, whose record is checked against these sources the same way. It is the opt-in and nothing else:
a Mac whose Xcode has a compiler that runs takes the committed metallibs too when the variable is
set, and the build says so, because those are the ones it then links. The APK workflow sets it:
with it the build script watches nothing of Xcode's, so the target directory the workflow keeps
between runs is not built again on each runner.

## The development boot

```sh
scripts/gpu-sources.sh          # work/src/reims-vgpu, work/src/metal2vulkan
scripts/build-gpu.sh            # build/gpu: dist (the library), bundle, host
scripts/build.sh                # ikernel
scripts/build-apk.sh            # the app (its package carries the display's relay)

export ANDROID_SERIAL=...       # the phone
adb install -r build/apk/idroid.apk
scripts/boot-gpu.sh             # scripts/boot-gpu.sh stop
adb shell am start -n dev.idroid.panel/.MainActivity
```

`boot-gpu.sh` expects the device as `scripts/boot.sh` leaves it (the root file system in
`/data/local/tmp/idroid/root`, the registry, a Data volume): a second copy of the
firmware beside the app's, 28 GB. The app must not be booting iOS itself: it shows this
system's frames when it is opened after the boot and has no firmware of its own
(`scripts/demo.sh` not run on this device). A device with the app's firmware alone needs
none of this: the tests and the measurements below take the app's (`IDROID_TARGET=app`).

What the boot switches off, and why, is in `scripts/boot-gpu.sh`: Core Animation's
precompiled pipelines, compressed images and compute blurs (it blurs with render passes),
the GPU for `cameracaptured`, SwiftUI's RenderBox on the GPU.

## Tests

```sh
scripts/build-guest.sh                           # tests/guest: metaldev, metaltri, metalsurf, metalblur, metalfetch
scripts/test-gpu.sh /usr/local/bin/metaltri      # a triangle and a compute pass, read back
scripts/test-gpu.sh --record /usr/local/bin/metaldev   # a device object from the record
scripts/test-gpu.sh --script gpu/tests/regress.sh      # ikernel's tests with a host beside them
scripts/test-gpu.sh --script gpu/tests/stress.sh       # several at once, one killed in flight
scripts/test-gpu.sh --script gpu/tests/kill.sh         # killed at points of its run
```

`test-gpu.sh` runs a program with a host of its own (its own socket and directory), this
build's, beside whatever system runs on the device. With `IDROID_TARGET=app` in the
environment it does so on the app's firmware and as the app's user: ikernel, the host and
the library go to the app's `files/dev` and run from there, so the package is not
involved and a change needs no new one. The Metal bundle is the root's, shared with the
system of that root: the script puts the build's there where it differs and refuses while
that system runs. `gpu/tests/lib-tests.sh` runs the library's own tests on the device.

`tests/guest/metalfetch.m` is the attachment-read test: a fragment function that reads
the colour it draws into (`[[color(n)]]`), checked pixel by pixel against what Metal
leaves. Its arguments shape the pass after the one Core Animation composites in:

```sh
# metalfetch [WIDTH HEIGHT [FORMAT [CELLS [ROUNDS [HEAP [THREE [SURFACE [SHORT [OVERLAP [PLAIN [MIXED [NOSEED [BLEND [READ0 [TILES [DRAWS]]]]]]]]]]]]]]]]
scripts/test-gpu.sh /usr/local/bin/metalfetch 512 512 115 4 2                                  # the plain shape
scripts/test-gpu.sh /usr/local/bin/metalfetch 1170 2532 80 10 2 0 1 1                          # three attachments, over a surface
scripts/test-gpu.sh /usr/local/bin/metalfetch 256 256 80 4 4 0 1 1 0 0 1 0 1                   # NOSEED: unloaded scratch reads
scripts/test-gpu.sh /usr/local/bin/metalfetch 256 256 80 4 3 0 1 1 0 0 1 0 1 0 1 4             # READ0 + TILES: overlapping primitives
scripts/test-gpu.sh /usr/local/bin/metalfetch 1168 2528 80 1 2 0 1 1 0 0 1 0 1 0 1 0 30        # DRAWS: long pass over colour 0
```

`THREE` gives the pass three colour attachments as Core Animation's have (the stored one,
then `RGBA16Float` and `R32Float` neither loaded nor stored), `SURFACE` renders into an
IOSurface's texture, `HEAP` puts the target in a heap, `SHORT` attaches only the first two
colours while the shader reads all three, `OVERLAP` makes each reading draw two triangles
over each other (Metal orders them in primitive order), `PLAIN` makes the two scratch
attachments Private rather than Memoryless, `MIXED` puts draws that write colour 0 alone
between the reading ones, `NOSEED` omits the seeding draw so the first fetch reads an
unloaded attachment, `BLEND` enables colour blending alongside in-place reads, `READ0`
reads and carries colour 0 across rounds with `MTLLoadActionLoad`, `TILES` draws each
reading step as `K` overlapping passes of 8×8-pixel tiles in a single draw, and `DRAWS`
sets the number of reading draws per cell. Every combination passes with 0 wrong pixels on
the Adreno 840 with the in-place attachment-read fixes below.

## Measuring frame rates

```sh
gpu/perf/boot-wait.sh           # boots with --log frames, opens the app, unlocks
gpu/perf/cpu.sh                 # until it shows the system quiet (a few minutes)
gpu/perf/drag.sh                # Home Screen pages; `drag.sh settings` scrolls Settings,
                                # `flick` flings the pages, `ends` flings past the last and first
```

All three take `IDROID_TARGET`: with `app`, `boot-wait.sh` has the app boot its own
system anew (the frame log through `files/ikernel.args`, for that boot), and the other
two read the app's log and processes.

`drag.sh` prints ikernel's swaps a second and the frames on the glass. It needs root on
the phone, and its coordinates are one phone's. On that phone (120 Hz) a page drag shows
100 to 108 frames a second and a scroll in Settings 111.

Things that make the numbers lie: a system just booted (busy for minutes); a warm phone
(it holds its processors' clocks down); a vendor that caps the refresh rate (MIUI: 60 Hz
at night, and 60 Hz whenever the screen is not being touched through Android's input).

Without root, `gpu-host`'s log counts the frames the window sent to the app's layer each second
(`the display: N frames to the app`), and `adb shell input swipe` drags
([docs/gpu/powervr.md](../docs/gpu/powervr.md) says how, on the Pixel 11 Pro).

`gpu-host -v` (the default) logs once a second per client its calls and the GPU's time,
and each second's frames from the compositor's swap to the window's picture (the frame hint);
`HOST_FLAGS=--trace` a line per command buffer; `kill -USR1` of the host dumps its rings
and queues to its log. In the line of calls, `asleep for completions` is no load and no
stall by itself: the process's completion thread sleeps in that call (`4/0x107`) until a
command buffer completes, so it takes about a second of every second at any frame rate.
`--no-frame-hint` runs the host with no performance hint session
(`gpu/host/frame_hint.hpp`), which keeps the CPUs of the host's threads fast while frames run
long: compare the two on a phone whose governor holds its CPUs slow.

`--trace-draws` is `--trace` with each render pass opened up: the fragment function of
every pipeline the pass sets, with `*N` for the draws made with it, the scissors, the
fragment textures and every colour attachment. A pass reads

```
#68/f80i+1#69/f115p/--+2#6a/f55p/-- R1170x2532/LS {fixed_frag_lph_cph} s0,0+1170x2532*4 …
```

— colour 0 is object `#68`, pixel format 80, made from an IOSurface (`i`), loaded and
stored; colours 1 and 2 are Private textures (`p`) of formats 115 and 55 that the pass
neither loads nor stores. The letter after a texture's format says how it was made: `p`
on its own, `h` in a heap, `b` over a buffer, `l` linear over one, `i` an IOSurface's,
`m` managed, `s` shared, `x` a shared one opened, `v` a view; upper case for Memoryless.

`--env NAME=VALUE` sets an environment variable before the library is loaded, for the
library's own diagnostics in a working copy. In the app both go in `files/gpu-host.args`,
one per line, which replaces the host's `-v` for that boot.

## Finding out what happens

- `adb shell kill -USR1 $(adb shell cat /data/local/tmp/idroid-gpu/host.pid)`: the host's
  rings, queues, each buffer's operations, the display's events and the surfaces, into
  `host.log`. `-USR2`: every thread's frames; one at a time (sampled every 130 ms, it
  ended the host once). The app's host: `adb shell run-as dev.idroid.panel sh -c 'kill
  -USR1 $(pidof libgpuhost.so)'`, into `files/gpu-host.log`.
- `adb shell kill -30 PID`: a guest process's threads, into `boot.log`
  ([docs/development.md](../docs/development.md)); the app's, as the app's user, into
  `files/ikernel.log`.
- `HOST_ENV='REIMS_VGPU_LOG=warn,reims_vgpu::trip=debug'`: the library's own times for
  each stage of a command buffer (it costs frame rate).
- `ikernel --log frames`: besides the swaps, the calls made to the host a second, with
  their time.
- `tests/guest/metaltri.m` also builds and runs on a Mac against the Mac's Metal: what a
  test expects is worth checking there before the transport is blamed.

## Things to know

- The frames go to the app's layer only while the app is in front; otherwise they fall
  back to the panel link (copied). `adb install` ends the app and moves the
  package, and with it the relay; the host starts the relay anew from where the package
  is then, so opening the app again is enough.
- With frames on the display link, a panel link client's `shot` gets a picture only once
  the screen stands still.
- Some phones refuse `adb shell input` (no INJECT_EVENTS for the shell): drive iOS with
  `scripts/panel.sh`, look at the screen with `adb exec-out screencap -p`.
- Where a boot ends at a lock screen: `scripts/panel.sh wake sleep 1.5 swipe 0.5 0.995
  0.5 0.35 0.2` unlocks.

## In-place attachment reads (`gpu/patches/metal2vulkan`)

On GPUs without `VK_EXT_attachment_feedback_loop_layout` (such as the Adreno 840 and
Mali-G715), `metal2vulkan` lowers Metal's framebuffer fetch (`[[color(n)]]`) to Vulkan's
own-inputs `VkRenderPass` (`subpassLoad` in `GENERAL` layout). Clean output on Core
Animation's compositor (0 differing pixels on App Library against the copy-form reference,
down from ~73,662) relies on four fixes in `gpu/patches/metal2vulkan`: clearing
`DontCare` colour loads to zero, enabling `VK_EXT_rasterization_order_attachment_access`
(and skipping per-draw in-pass barriers beyond the load-to-first-read barrier when it is
active), emitting an explicit load-to-first-read `BY_REGION` barrier, and using a
two-subpass own-inputs `VkRenderPass` on Qualcomm proprietary drivers for single-sample
passes with ≥ 1 colour attachment to avoid an Adreno FlexRender direct-mode vs. GMEM
split bug (which also affects `VK_KHR_dynamic_rendering_local_read`).

For ARM Mali drivers that report `VK_EXT_robustness2::nullDescriptor` (tested on
Mali-G715 `v1.r54p3` / Pixel 9a and Mali-G2 Ultra NX `v1.r56p0` / MT6995),
`gpu/patches/metal2vulkan` makes five optional features per-device instead of part of the
required floor (`robustImageAccess2`, `shaderClipDistance`,
`shaderTessellationAndGeometryPointSize`, `multiViewport`,
`vertexPipelineStoresAndAtomics`) and allows `VK_EXT_external_memory_host` pointer imports
to fall back to non-coherent `HOST_VISIBLE` memory types (preferring `HOST_CACHED`) on
`aarch64` Android with `VK_DRIVER_ID_ARM_PROPRIETARY` when `Shared` coherence is active
and `vkMapMemory` maps the imported pages in-place at the caller's pointer (leveraging
ARMv8/v9 PIPT data caches so `Coherence` flush/invalidate covers cross-process `memfd`
aliases). `gpu/patches/reims-vgpu` extends `EscapedCopies` `use_heap` declarations to
direct non-coherent imports so escaped GPU-address-only accesses receive submission flush
and completion invalidate without CPU copy-in. All other platforms and drivers keep the
`HOST_COHERENT`-only requirement and copy fallback.

`logicOp` and `dualSrcBlend` are optional too (`gpu/patches/metal2vulkan/0034`). A driver
without them (Mali-G720 and Immortalis-G925 report neither) is above the floor where it meets
the rest of it: the translator still takes `Copy` and `NoOp` without a logic operation, and
refuses only a pipeline that asks for another logic operation, or whose fragment function
declares a second colour output (`[[color(0), index(1)]]`), whether or not a blend reads it.
Only that pipeline fails, not the device.

See [docs/gpu/in-place-attachment-reads.md](../docs/gpu/in-place-attachment-reads.md) for
the full root-cause breakdown, standalone Vulkan reproducer table, compatibility
invariants, and performance analysis.

On devices without rasterization ordering, eligible single-sample triangle-list
draws that use `[[color(n)]]` restart the render pass once before the first
triangle. An in-pass barrier lets in-place reads see earlier triangles' writes.
The workaround skips draws with visibility results and
non-indexed draws whose vertex shader reads draw bases.

## What does not work yet

- In the app: tried on one phone, with a Data volume that had booted before. The first
  boot of a new Data volume with the GPU, and a device whose GPU the library refuses,
  have not been run.
- `cameracaptured` gets no GPU, Core Animation's precompiled pipelines and compressed
  images are off, SwiftUI's RenderBox draws on the CPU (`scripts/boot-gpu.sh` says why:
  an Adreno shader compiler crash, and shaders that read the attachment they draw into;
  RenderBox has not yet been re-tested with the in-place read fixes above).
- Core Animation's compute kernels are slow on Adreno (an imageblock is emulated with
  threadgroup memory and barriers). Its blurs are switched to render passes for that; the
  backdrop's capture and the variable blur still run as kernels.
  `tests/guest/metalblur.m` times one of the kernels by itself.
- Video: a YCbCr `444f` plane texture samples a wrong green on Adreno, and render targets
  of the `RGB84442P` plane format are refused.
- In `gpu-host`: surface seeds and refills, dormant blocks and the copying form of the
  surface block call are not offered.
- The library's own tests on the Adreno 840: 2850 of 2871 passed when the port was made
  (`gpu/tests/lib-tests.sh`).

## The library on a Mac

Not needed for the phone. The library and the bundle also build for the Mac itself
(`cargo xtask dist`, and `make peer-test-build` in `guest/bundle`, whose `peer_tests`
runs the bundle against the library in one process: the model `kernel/gpu.cpp` and
`gpu-host` were written from is its `class Kext`). The library refuses MoltenVK there and
wants Mesa's KosmicKrisp driver beside the executable (`libvulkan_kosmickrisp.dylib`,
`libvulkan.1.dylib`), and its build wants `ld.lld` and `lld-link` on the path (the NDK
has them).

## The patches

`gpu/patches/NAME/` is this tree's changes to one upstream source as a series:
`NNNN-subject.patch`, each one change with its reason (`git format-patch`'s, applied in order by
`git am`). In `work/src/NAME` the series is the branch `idroid`: the pinned commit, then what
`prepare.sh` does to it where there is one, then a commit for each patch.
`refs/idroid/base` names the commit the series starts after.

```sh
scripts/gpu-sources.sh          # says whether each working copy matches its patches; applies them
                                # anew where they or the pin changed and the copy holds no work
scripts/gpu-sources.sh save     # the working copy's commits -> gpu/patches/NAME (commit those)
```

- **A new change** is a new commit on `idroid`, its message saying what and why, with a
  `Signed-off-by:` and an `Upstream-Status:` line (below). Then `save`.
- **A change to an existing patch** goes into that patch's commit:
  `git commit --fixup=<its commit>`, then `git rebase -i --autosquash refs/idroid/base`. Then
  `save`; only the patches that changed are written again.
- **A newer upstream commit:** change the source's line in `gpu/sources.lock` and run
  `scripts/gpu-sources.sh`. It fetches
  the commit, prepares it and applies the series three-way. Where a patch no longer applies,
  `git am` stops at that patch with the conflict in the files: resolve it, `git am --continue`,
  and `save` once the series is through. A patch upstream has taken whole is left out, and the
  script says so: `save` then drops it from `gpu/patches`.
- **A patch sent upstream:** each patch's message ends with `Upstream-Status:` `Pending` (not
  sent), `Submitted <url>`, or `Inappropriate [why]` (iDroid's alone, as the first of
  `reims-vgpu`'s). Once upstream has it, delete the patch and move the pin past it.

The patches of a source apply in order, and a later one may build on an earlier one's lines:
`iDroid:` in a message names the commit of this repository (and its pull request) the change came
with. What `save` writes does not depend on whose git writes it, so a patch's file changes only
where its commit does.

`scripts/test-gpu-patches.sh` checks the series as commits, in working copies of its own
(`build/gpu-patches`): that they apply and read as a `save` would write them, and that each commit
compiles by itself (`cargo check` of metal2vulkan's translator and runtime and of reims-vgpu's
Vulkan and graphics crates, on a Linux host). The `GPU patches` workflow runs it where the
patches, the pins or these scripts change.

## Licenses

reims-vgpu and metal2vulkan are their authors', each under the GNU GPL version 2 or later
or the GNU LGPL version 3 or later, at the user's choice. The patches here are changes to
them and carry their licenses. `gpu-host` includes reims-vgpu's wire and kext headers and
links its library.

Turnip is Mesa's, under the MIT license; libadrenotools and its linkernsbypass are Billy Laws',
under the BSD 2-clause license. Neither is in this repository: `scripts/gpu-sources.sh` fetches
them, and `scripts/build-apk.sh` adds their licenses to the package's notices
(`build/gpu/driver/LICENSES.txt`).

#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later

# What scripts/gpu-sources.sh does to reims-vgpu's pinned commit before the patches here: the
# mechanical first step of the library's Android port, in the crates the library is made of. Run
# in the working copy; its result is the commit the series starts after, so the patches hold
# only what was written by hand, and a newer upstream commit gets its new sites rewritten too.
set -eu
python3 "$(dirname "$0")/android-as-linux.py" . \
    reims-vgpu reims-vgpu-c reims-vgpu-graphics reims-vgpu-video reims-vgpu-vulkan

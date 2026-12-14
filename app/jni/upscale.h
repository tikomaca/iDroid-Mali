// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <android/hardware_buffer.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// What the upscaler made of a frame: its own output buffer, in the panel's resolution and
// with a fence of the pass's own, or the frame as it came (buffer NULL) where the pass is
// off, unasked-for, or failed. fence_in, where one came with the frame, is consumed (waited
// on and closed) whether the pass runs or not, so the caller hands the frame over once.
struct UpscaleResult {
  uint64_t id;               // the pass's own id space, for the log
  AHardwareBuffer* buffer;   // the pool's buffer, not the frame's; the pool keeps owning it
  int width, height;         // the panel's resolution
  int fence;                 // the pass's end, as an acquire fence for the layer; -1 never
};

// Upscales one frame into the panel's resolution, or says no (buffer NULL). out_w/out_h is
// the panel's own resolution, in_w/in_h the frame's. Thread-safe by the display link's own
// lock: one call at a time, from the link's thread.
struct UpscaleResult upscale_frame(AHardwareBuffer* frame, int fence_in, int in_w, int in_h,
                                  int out_w, int out_h);

#ifdef __cplusplus
}
#endif

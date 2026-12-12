// SPDX-License-Identifier: GPL-3.0-or-later

/* Records what a guest's driver reads of reims-vgpu's graphics device before it opens a
 * context, on the host this runs on: the registers a driver's start reads and the device info
 * the host wrote into the region. ikernel answers a guest's Metal bundle from the record where
 * no host is attached (kernel/gpu.cpp).
 *
 *   record-device OUT_FILE
 *
 * The driver takes none of the features the host offers from bit 3 (DRIVER_FEATURES stays 0),
 * as an ikernel that carries none of them out. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "reims_graphics_wire.h"
#include "reims_vgpu.h"

static void raised(void *ctx, uint32_t vector) {
    (void)ctx;
    (void)vector;
}

/* The record, little-endian: this header, then the RgfxDeviceInfo and the RgfxVideoCaps as the
 * region holds them at RGFX_DEVICE_INFO_OFFSET. */
typedef struct {
    uint32_t magic; /* "IGDV" */
    uint32_t wire_version;
    uint64_t region_size;
    uint64_t features;     /* FEATURES_LO, _HI as offered */
    uint64_t taken;        /* DRIVER_FEATURES_LO, _HI as read back after DRIVER_READY */
    uint32_t features_ext; /* FEATURES_EXT as offered */
    uint32_t device_info_size;
    uint32_t video_caps_size;
    uint32_t reserved;
} Record;

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: record-device OUT_FILE\n");
        return 2;
    }
    RvgGraphicsCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.struct_size = sizeof cb;
    cb.raise_interrupt = raised;
    RvgGraphicsDeviceConfig c;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c;
    c.callbacks = &cb;
    c.guest_arch = RVG_GUEST_ARCH_ARM64;
    c.doorbell_pages = 1;
    RvgGraphicsDevice *d = NULL;
    RvgStatus status = rvg_graphics_device_create(&c, &d);
    if (status != RVG_OK || !d) {
        fprintf(stderr, "record-device: no graphics device (status %u)\n", status);
        return 1;
    }
    uint64_t size = 0;
    const uint8_t *region = rvg_graphics_device_region(d, &size);
    Record r;
    memset(&r, 0, sizeof r);
    r.magic = 0x56444749;
    if (rvg_graphics_device_mmio_read(d, RGFX_REG_MAGIC) != RGFX_MAGIC) {
        fprintf(stderr, "record-device: not the device\n");
        return 1;
    }
    r.wire_version = rvg_graphics_device_mmio_read(d, RGFX_REG_VERSION);
    r.region_size = (uint64_t)rvg_graphics_device_mmio_read(d, RGFX_REG_REGION_SIZE_HI) << 32 |
                    rvg_graphics_device_mmio_read(d, RGFX_REG_REGION_SIZE_LO);
    r.features = (uint64_t)rvg_graphics_device_mmio_read(d, RGFX_REG_FEATURES_HI) << 32 |
                 rvg_graphics_device_mmio_read(d, RGFX_REG_FEATURES_LO);
    r.features_ext = rvg_graphics_device_mmio_read(d, RGFX_REG_FEATURES_EXT);
    /* The driver's start: reset, no feature taken, ready. */
    rvg_graphics_device_mmio_write_taking(d, RGFX_REG_STATUS, RGFX_STATUS_RESET);
    rvg_graphics_device_mmio_write_taking(d, RGFX_REG_STATUS, RGFX_STATUS_DRIVER_READY);
    if (rvg_graphics_device_mmio_read(d, RGFX_REG_STATUS) != RGFX_STATUS_DRIVER_READY) {
        fprintf(stderr, "record-device: the device did not take DRIVER_READY\n");
        return 1;
    }
    r.taken = (uint64_t)rvg_graphics_device_mmio_read(d, RGFX_REG_DRIVER_FEATURES_HI) << 32 |
              rvg_graphics_device_mmio_read(d, RGFX_REG_DRIVER_FEATURES_LO);
    r.device_info_size = sizeof(RgfxDeviceInfo);
    r.video_caps_size = sizeof(RgfxVideoCaps);
    const uint32_t bytes = r.device_info_size + r.video_caps_size;
    if (!region || size != r.region_size || RGFX_DEVICE_INFO_OFFSET + bytes > size) {
        fprintf(stderr, "record-device: the region is %llu bytes, the register says %llu\n",
                (unsigned long long)size, (unsigned long long)r.region_size);
        return 1;
    }
    RgfxDeviceInfo info;
    memcpy(&info, region + RGFX_DEVICE_INFO_OFFSET, sizeof info);
    FILE *f = fopen(argv[1], "wb");
    if (!f || fwrite(&r, sizeof r, 1, f) != 1 ||
        fwrite(region + RGFX_DEVICE_INFO_OFFSET, bytes, 1, f) != 1 || fclose(f) != 0) {
        fprintf(stderr, "record-device: cannot write %s\n", argv[1]);
        return 1;
    }
    printf("wire %u, region %llu MiB, features 0x%llx ext 0x%x, taken 0x%llx, device info "
           "version %u, %u + %u bytes\n",
           r.wire_version, (unsigned long long)(r.region_size >> 20),
           (unsigned long long)r.features, r.features_ext, (unsigned long long)r.taken,
           info.version, r.device_info_size, r.video_caps_size);
    rvg_graphics_device_release(d);
    return 0;
}

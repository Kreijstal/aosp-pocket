// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stddef.h>

// private_handle_t bit 0 belongs to AOSP's framebuffer. Keep the software
// handle ABI and identify Pocket's linear DMA-BUF layout with a separate bit.
#define POCKET_GRALLOC_DMABUF 2

static inline size_t pocket_color_stride(size_t width, int flags) {
    // Turnip linear images need a 64-byte aligned pitch. Use 64 pixels so
    // all color formats, including RGB565, have an unambiguous layout.
    size_t mask = flags == POCKET_GRALLOC_DMABUF ? 63 : 1;
    return (width + mask) & ~mask;
}

static inline size_t pocket_color_rows(size_t height, int flags) {
    // A6xx GMEM stores cover groups of four rows.
    size_t mask = flags == POCKET_GRALLOC_DMABUF ? 3 : 1;
    return (height + mask) & ~mask;
}

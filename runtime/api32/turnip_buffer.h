// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "gralloc_layout.h"
#include <errno.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <unistd.h>

// API 32 libdmabufheap's C interface handles both DMA heaps and ION.
struct BufferAllocator;
extern "C" BufferAllocator* CreateDmabufHeapBufferAllocator();
extern "C" int DmabufHeapAllocSystem(BufferAllocator*, bool cpu_access,
                                    size_t length, unsigned heap_flags, size_t legacy_align);

static inline int pocket_alloc_dmabuf(size_t size) {
    static BufferAllocator* allocator = CreateDmabufHeapBufferAllocator();
    if (!allocator) return -ENOMEM;
    return DmabufHeapAllocSystem(allocator, true, size, 0, 0);
}

static inline int pocket_cpu_sync(int fd, uint64_t phase) {
    // Gralloc 0.x doesn't pass usage to unlock. Pair the same access flags
    // on both sides, including reads of buffers written by the GPU.
    struct dma_buf_sync sync = {phase | DMA_BUF_SYNC_RW};
    int result;
    do {
        result = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    } while (result < 0 && (errno == EINTR || errno == EAGAIN));
    return result < 0 ? -errno : 0;
}

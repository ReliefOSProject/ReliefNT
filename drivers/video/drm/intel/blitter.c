/* SPDX-License-Identifier: Apache-2.0 */
/* Adapted from XJ380m-gpu intel/intel_skylake_ring.cpp and intel_command.cpp
 * at 339e78b. Skylake PRM Vol. 2c and Vol. 6, BCS and MI instructions.
 */
#include "hd520.h"

#define BCS_TAIL 0x22030u
#define BCS_HEAD 0x22034u
#define BCS_START 0x22038u
#define BCS_CONTROL 0x2203cu
#define BCS_STATUS_MASK 0x22098u
#define BCS_MODE 0x2209cu
#define BCS_IRQ_MASK 0x220a8u
#define BCS_GFX_MODE 0x2229cu
#define BCS_STOP (1u << 8)
#define BCS_IDLE (1u << 9)
#define BCS_BYPASS (1u << 1)
#define BCS_OTHER_SCHEDULER ((1u << 15) | (1u << 9))
#define BCS_HEAD_MASK 0x1ffffcu
#define BCS_CONTROL_MASK 0x1ff001u
#define BCS_RING_CONTROL ((HD520_RING_BYTES - HD520_PAGE) | 1)

/** @brief Flush intersecting 64-byte CPU lines before a GGTT engine handoff. */
static void flush_lines(const struct hd520_device *device, uintptr_t start, uintptr_t end)
{
    uintptr_t line = start & ~(uintptr_t)63;
    if (device->flushopt) {
        for (; line < end; line += 64)
            __asm__ volatile("clflushopt (%0)" :: "r"(line) : "memory");
    } else {
        for (; line < end; line += 64)
            __asm__ volatile("clflush (%0)" :: "r"(line) : "memory");
    }
}

void hd520_cache_flush(const struct hd520_device *device, const void *cpu, uint32_t bytes)
{
    uintptr_t start = (uintptr_t)cpu;
    flush_lines(device, start, start + bytes);
    __asm__ volatile("mfence" ::: "memory");
}

void hd520_cache_flush_rect(const struct hd520_device *device, const void *cpu, uint32_t pitch,
                            struct framebuffer_damage rect)
{
    for (uint32_t y = rect.y1; y < rect.y2; ++y) {
        uintptr_t row = (uintptr_t)cpu + (uint64_t)y * pitch;
        flush_lines(device, row + rect.x1 * 4, row + rect.x2 * 4);
    }
    __asm__ volatile("mfence" ::: "memory");
}

/** @brief Verify ownership of the programmed GGTT ring and direct scheduler. */
static bool live(const struct hd520_device *device)
{
    return (hd520_read(device, HD520_FORCEWAKE_ACK) & 1) &&
           !(hd520_read(device, BCS_GFX_MODE) & BCS_OTHER_SCHEDULER) &&
           (hd520_read(device, BCS_CONTROL) & BCS_CONTROL_MASK) == BCS_RING_CONTROL &&
           hd520_read(device, BCS_START) == device->buffers.ring_map.address &&
           hd520_read(device, BCS_TAIL) == device->blitter.tail;
}

int hd520_blitter_start(struct hd520_device *device)
{
    struct hd520_blitter *blitter = &device->blitter;
    const struct hd520_buffers *buffers = &device->buffers;
    if (!hd520_accessible(device) || !(hd520_read(device, HD520_FORCEWAKE_ACK) & 1))
        return -EIO;
    uint32_t control = hd520_read(device, BCS_CONTROL);
    if (blitter->claimed || (control & 1) ||
        (hd520_read(device, BCS_GFX_MODE) & BCS_OTHER_SCHEDULER))
        return -EBUSY;
    *blitter = (struct hd520_blitter){
        .saved_control = control & BCS_CONTROL_MASK,
        .saved_mode = hd520_read(device, BCS_MODE) & (BCS_STOP | BCS_BYPASS),
        .saved_start = hd520_read(device, BCS_START),
        .saved_head = hd520_read(device, BCS_HEAD) & BCS_HEAD_MASK,
        .saved_tail = hd520_read(device, BCS_TAIL),
        .saved_status_mask = hd520_read(device, BCS_STATUS_MASK),
        .saved_irq_mask = hd520_read(device, BCS_IRQ_MASK),
        .claimed = true,
    };
    hd520_write(device, BCS_MODE, (BCS_STOP << 16) | BCS_STOP);
    int ret = hd520_wait(device, BCS_MODE, BCS_IDLE, BCS_IDLE);
    if (ret)
        return ret;

    hd520_cache_flush(device, buffers->ring.cpu, HD520_RING_BYTES);
    hd520_cache_flush(device, buffers->fence.cpu, 64);
    hd520_write(device, BCS_STATUS_MASK, UINT32_MAX);
    hd520_write(device, BCS_IRQ_MASK, UINT32_MAX);
    hd520_write(device, BCS_TAIL, 0);
    hd520_write(device, BCS_HEAD, 0);
    hd520_write(device, BCS_START, buffers->ring_map.address);
    hd520_write(device, BCS_CONTROL, BCS_RING_CONTROL);
    if (!live(device))
        return -EIO;
    hd520_write(device, BCS_MODE, (BCS_STOP | BCS_BYPASS) << 16);
    return hd520_read(device, BCS_MODE) & (BCS_STOP | BCS_BYPASS) ? -EIO : 0;
}

/** @brief Check linear 32bpp geometry and the complete encoded pixel extent. */
static bool surface_valid(const struct hd520_surface *surface, struct framebuffer_damage rect)
{
    return rect.x1 < rect.x2 && rect.y1 < rect.y2 &&
           rect.x2 <= surface->width && rect.y2 <= surface->height &&
           surface->width <= 8176 && surface->height <= 4096 &&
           surface->pitch >= surface->width * 4 && surface->pitch <= 32767 &&
           !(surface->pitch & 3) && !(surface->address & (HD520_PAGE - 1)) &&
           (uint64_t)surface->pitch * (rect.y2 - 1) + rect.x2 * 4 <= surface->bytes &&
           (uint64_t)surface->address + surface->bytes <= (1ULL << 32);
}

/** @brief Submit one XY_SRC_COPY_BLT and its Gen9 MI_FLUSH_DW QWord fence. */
int hd520_blitter_submit(struct hd520_device *device, const struct hd520_surface *source,
                         const struct hd520_surface *target, struct framebuffer_damage rect)
{
    if (!surface_valid(source, rect) || !surface_valid(target, rect) ||
        (source->address < (uint64_t)target->address + target->bytes &&
         target->address < (uint64_t)source->address + source->bytes))
        return -EINVAL;
    struct hd520_blitter *blitter = &device->blitter;
    const struct hd520_buffers *buffers = &device->buffers;
    if (!blitter->claimed || !hd520_accessible(device) || !live(device) ||
        !buffers->fence.cpu || blitter->sequence == UINT64_MAX)
        return -EIO;
    if (blitter->pending || (hd520_read(device, BCS_HEAD) & BCS_HEAD_MASK) != blitter->tail ||
        !(hd520_read(device, BCS_MODE) & BCS_IDLE))
        return -EBUSY;
    if (hd520_ggtt_check(device, &buffers->ring_map) ||
        hd520_ggtt_check(device, &buffers->fence_map))
        return -EIO;

    uint32_t top_left = (rect.y1 << 16) | rect.x1;
    uint32_t bottom_right = (rect.y2 << 16) | rect.x2;
    uint64_t fence = ++blitter->sequence;
    /* A 64-byte stream fits every ring slot, including the last one. */
    const uint32_t commands[16] = {
        (2u << 29) | (0x53u << 22) | (3u << 20) | 8u,
        (3u << 24) | (0xccu << 16) | target->pitch,
        top_left, bottom_right, target->address, 0, top_left, source->pitch,
        source->address, 0,
        (0x26u << 23) | (1u << 18) | (1u << 14) | 3u,
        buffers->fence_map.address | 4u, 0, (uint32_t)fence, (uint32_t)(fence >> 32), 0,
    };
    void *slot = (uint8_t *)buffers->ring.cpu + blitter->tail;
    __builtin_memcpy(slot, commands, sizeof(commands));
    hd520_cache_flush(device, slot, sizeof(commands));
    /* The posted tail can reach the engine even if its readback fails. */
    blitter->pending = true;
    blitter->deadline = hd520_deadline(HD520_TIMEOUT_US);
    blitter->tail = (blitter->tail + sizeof(commands)) & (HD520_RING_BYTES - 1);
    hd520_write(device, BCS_TAIL, blitter->tail);
    return live(device) ? 0 : -EIO;
}

/** @brief Retire a copy only after the write fence and ring head both reach it. */
int hd520_blitter_poll(struct hd520_device *device)
{
    struct hd520_blitter *blitter = &device->blitter;
    if (!blitter->pending)
        return 0;
    if (!hd520_accessible(device) || !live(device))
        return -EIO;

    const volatile uint64_t *status = device->buffers.fence.cpu;
    hd520_cache_flush(device, (const void *)status, 64);
    uint64_t completed = *status;
    if (completed > blitter->sequence)
        return -EIO;
    if (completed == blitter->sequence &&
        (hd520_read(device, BCS_HEAD) & BCS_HEAD_MASK) == blitter->tail &&
        (hd520_read(device, BCS_MODE) & BCS_IDLE)) {
        blitter->pending = false;
        return 0;
    }
    return hd520_poll(&blitter->deadline) ? -EAGAIN : -ETIMEDOUT;
}

int hd520_blitter_drain(struct hd520_device *device)
{
    int ret;
    do {
        ret = hd520_blitter_poll(device);
    } while (ret == -EAGAIN);
    return ret;
}

int hd520_blitter_stop(struct hd520_device *device)
{
    struct hd520_blitter *blitter = &device->blitter;
    if (!blitter->claimed)
        return 0;
    if (!hd520_accessible(device) || !(hd520_read(device, HD520_FORCEWAKE_ACK) & 1) ||
        (hd520_read(device, BCS_GFX_MODE) & BCS_OTHER_SCHEDULER))
        return -EIO;
    if ((hd520_read(device, BCS_CONTROL) & 1) &&
        hd520_read(device, BCS_START) != device->buffers.ring_map.address)
        return -EIO;
    /* STOP may idle the parser before its last destination write. */
    int ret = hd520_blitter_drain(device);
    if (ret)
        return ret;

    hd520_write(device, BCS_MODE, (BCS_STOP << 16) | BCS_STOP);
    ret = hd520_wait(device, BCS_MODE, BCS_IDLE, BCS_IDLE);
    if (ret)
        return ret;
    hd520_write(device, BCS_CONTROL, blitter->saved_control);
    if ((hd520_read(device, BCS_CONTROL) & BCS_CONTROL_MASK) != blitter->saved_control)
        return -EIO;
    hd520_write(device, BCS_TAIL, blitter->saved_tail);
    hd520_write(device, BCS_HEAD, blitter->saved_head);
    hd520_write(device, BCS_START, blitter->saved_start);
    hd520_write(device, BCS_IRQ_MASK, blitter->saved_irq_mask);
    hd520_write(device, BCS_STATUS_MASK, blitter->saved_status_mask);
    hd520_write(device, BCS_MODE, ((BCS_STOP | BCS_BYPASS) << 16) | blitter->saved_mode);
    (void)hd520_read(device, BCS_MODE);
    blitter->claimed = false;
    return 0;
}

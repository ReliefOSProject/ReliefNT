/* SPDX-License-Identifier: Apache-2.0 */
/* Adapted from XJ380m-gpu intel/intel_skylake_device.cpp at 339e78b.
 * The ReliefNT DRM provider owns the selected PCI function and all its DMA.
 */
#include <asm/processor.h>
#include "hd520.h"
#include "i915_gem_object.h"
#include <reliefnt/console.h>
#include <reliefnt/heap.h>
#include <reliefnt/mm.h>
#include <reliefnt/module.h>
#include <linux/ktime.h>
#include <reliefnt/time.h>

#define REGISTER_BYTES (2u * HD520_MIB)
#define GGTT_OFFSET (8u * HD520_MIB)
#define PCI_MEMORY 2u
#define PCI_MASTER 4u
#define FORCEWAKE_GET 0x00010001u
#define FORCEWAKE_PUT 0x00010000u

struct hd520_device hd520 = {.front = -1, .back = -1};

uint32_t hd520_read(const struct hd520_device *device, uint32_t reg)
{
    return readl(&device->mmio[reg / sizeof(uint32_t)]);
}

void hd520_write(struct hd520_device *device, uint32_t reg, uint32_t value)
{
    writel(value, &device->mmio[reg / sizeof(uint32_t)]);
}

struct hd520_deadline hd520_deadline(uint32_t usec)
{
    return (struct hd520_deadline){
        .expires = ktime_get_ns() + (u64)usec * NSEC_PER_USEC,
        .polls = 1000000,
    };
}

bool hd520_poll(struct hd520_deadline *deadline)
{
    if (!deadline->polls || ktime_get_ns() >= deadline->expires)
        return false;
    --deadline->polls;
    cpu_relax();
    return true;
}

int hd520_wait(const struct hd520_device *device, uint32_t reg,
               uint32_t mask, uint32_t value)
{
    struct hd520_deadline deadline = hd520_deadline(HD520_TIMEOUT_US);
    do {
        uint32_t readback = hd520_read(device, reg);
        if (readback == UINT32_MAX)
            return -EIO;
        if ((readback & mask) == value)
            return 0;
    } while (hd520_poll(&deadline));
    return -ETIMEDOUT;
}

static uint32_t config(const struct hd520_device *device, uint8_t offset)
{
    uint32_t value;
    return pci_read_config_dword(device->pdev, offset, &value) ? UINT32_MAX : value;
}

static void set_command(const struct hd520_device *device, uint16_t command)
{
    (void)pci_write_config_word(device->pdev, 4, command);
}

static uint64_t bar(const struct hd520_device *device, uint8_t offset, uint32_t type)
{
    uint32_t low = config(device, offset), high = config(device, offset + 4);
    if ((low & 15) != type || high == UINT32_MAX)
        return 0;
    return (uint64_t)high << 32 | (low & ~15u);
}

static uint32_t ggtt_size(const struct hd520_device *device)
{
    uint32_t ggms = (config(device, 0x50) >> 6) & 3;
    return ggms ? (1u << ggms) * HD520_MIB : 0;
}

/** @brief Read the PCI power capability without waking or reassigning the GPU. */
static int check_power_capability(struct hd520_device *device, uint32_t command)
{
    if (!(command & (1u << 20)))
        return 0;
    uint32_t offset = config(device, 0x34) & 0xff;
    uint64_t visited = 0;
    while (offset) {
        if (offset < 0x40 || offset > 0xfc || (offset & 3) ||
            (visited & (1ULL << (offset / 4))))
            return -EIO;
        visited |= 1ULL << (offset / 4);
        uint32_t cap = config(device, (uint8_t)offset);
        if ((cap & 0xff) == 1) {
            if (offset > 0xf8 || (config(device, (uint8_t)(offset + 4)) & 3))
                return -EOPNOTSUPP;
            device->pm_cap = (uint8_t)offset;
            return 0;
        }
        offset = (cap >> 8) & 0xff;
    }
    return 0;
}

bool hd520_accessible(const struct hd520_device *device)
{
    return device->mmio && config(device, 0) == 0x19168086u &&
           (config(device, 4) & PCI_MEMORY) &&
           (!device->pm_cap || !(config(device, device->pm_cap + 4) & 3)) &&
           bar(device, 0x10, 4) == device->gttmmadr &&
           bar(device, 0x18, 12) == device->gmadr &&
           ggtt_size(device) == device->ggtt_bytes;
}

/** @brief Hold the independent GTI and render wake domains through retirement. */
static int acquire_forcewake(struct hd520_device *device)
{
    if (!hd520_accessible(device))
        return -EIO;
    if ((hd520_read(device, HD520_FORCEWAKE) | hd520_read(device, HD520_FORCEWAKE_ACK) |
         hd520_read(device, HD520_RENDER_WAKE) | hd520_read(device, HD520_RENDER_ACK)) & 1)
        return -EBUSY;
    device->awake = true;
    hd520_write(device, HD520_FORCEWAKE, FORCEWAKE_GET);
    int ret = hd520_wait(device, HD520_FORCEWAKE_ACK, 1, 1);
    if (!ret) {
        device->render_awake = true;
        hd520_write(device, HD520_RENDER_WAKE, FORCEWAKE_GET);
        ret = hd520_wait(device, HD520_RENDER_ACK, 1, 1);
    }
    return ret;
}

static bool cache_line_supported(struct hd520_device *device)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid(1, &eax, &ebx, &ecx, &edx);
    if (!(edx & (1u << 19)) || ((ebx >> 8) & 0xff) != 8)
        return false;
    /* A Skylake CPU implements CPUID leaf 7. Fall back to CLFLUSH if masked. */
    cpuid(7, &eax, &ebx, &ecx, &edx);
    device->flushopt = (ebx & (1u << 23)) != 0;
    return true;
}

static int alloc_buffer(struct hd520_device *device, struct hd520_buffer *buffer, size_t size)
{
    buffer->cpu = dma_alloc_coherent(&device->pdev->dev, size, &buffer->dma_addr, GFP_KERNEL);
    if (!buffer->cpu) return -ENOMEM;
    buffer->size = size;
    return 0;
}

static void free_buffer(struct hd520_device *device, struct hd520_buffer *buffer)
{
    if (!buffer->cpu) return;
    dma_free_coherent(&device->pdev->dev, buffer->size, buffer->cpu, buffer->dma_addr);
    *buffer = (struct hd520_buffer){0};
}

static int map_buffer(struct hd520_device *device, struct hd520_mapping *mapping,
                      struct hd520_buffer *buffer)
{
    int ret = alloc_buffer(device, buffer, (size_t)mapping->pages * HD520_PAGE);
    if (ret) return ret;
    /* Display and blitter write these buffers through a different cache path. */
    hd520_cache_flush(device, buffer->cpu, (uint32_t)buffer->size);
    return hd520_ggtt_map(device, mapping, buffer->dma_addr, mapping->pages);
}

static struct hd520_surface scanout(const struct hd520_device *device, unsigned index)
{
    const struct hd520_display *display = &device->display;
    return (struct hd520_surface){
        .address = device->buffers.scanout_map[index].address,
        .width = display->mode.hdisplay, .height = display->mode.vdisplay,
        .pitch = display->pitch, .bytes = display->bytes,
    };
}

/** @brief Check real BCS output in private storage before exposing the device. */
static int check_blitter(struct hd520_device *device)
{
    struct hd520_buffers *buffers = &device->buffers;
    int ret = alloc_buffer(device, &buffers->probe, HD520_PAGE);
    if (ret)
        return ret;
    ret = hd520_ggtt_map(device, &buffers->source_map, buffers->probe.dma_addr, 1);
    if (ret)
        return ret;
    uint32_t *source_pixels = buffers->probe.cpu;
    const struct framebuffer_damage rect = {1, 1, 5, 5};
    const struct hd520_surface source = {
        .address = buffers->source_map.address, .width = 8, .height = 8,
        .pitch = 64, .bytes = HD520_PAGE,
    };
    for (unsigned y = rect.y1; y < rect.y2; ++y)
        for (unsigned x = rect.x1; x < rect.x2; ++x)
            source_pixels[y * 16 + x] = 0xa5820000u | (y << 8) | x;
    hd520_cache_flush(device, source_pixels, HD520_PAGE);
    struct hd520_surface target = scanout(device, 0);
    ret = hd520_blitter_submit(device, &source, &target, rect);
    if (!ret)
        ret = hd520_blitter_drain(device);
    if (ret)
        return ret;
    const uint32_t *target_pixels = buffers->scanout[0].cpu;
    hd520_cache_flush(device, target_pixels, target.pitch * 6);
    for (unsigned y = 0; y < 6; ++y) {
        for (unsigned x = 0; x < 6; ++x) {
            uint32_t expect = x >= rect.x1 && x < rect.x2 && y >= rect.y1 && y < rect.y2
                ? source_pixels[y * 16 + x] : 0;
            if (target_pixels[y * (target.pitch / 4) + x] != expect)
                return -EIO;
        }
    }
    ret = hd520_ggtt_unmap(device, &buffers->source_map);
    if (!ret)
        free_buffer(device, &buffers->probe);
    return ret;
}

/** @brief Stop submission, retire both hardware owners and restore the PCI command. */
static int quiesce(void *context)
{
    struct hd520_device *device = context;
    device->ready = false;
    int display_ret = hd520_display_restore(device);
    int ret = hd520_blitter_stop(device);
    if (display_ret || ret)
        return display_ret ? display_ret : ret;
    ret = hd520_ggtt_clear(device);
    if (ret)
        return ret;
    if (device->mastering) {
        if (!hd520_accessible(device))
            return -EIO;
        set_command(device, device->command);
        if ((uint16_t)config(device, 4) != device->command)
            return -EIO;
        device->mastering = false;
    }
    if (device->render_awake) {
        if (!hd520_accessible(device))
            return -EIO;
        hd520_write(device, HD520_RENDER_WAKE, FORCEWAKE_PUT);
        ret = hd520_wait(device, HD520_RENDER_ACK, 1, 0);
        if (ret)
            return ret;
        device->render_awake = false;
    }
    if (device->awake) {
        if (!hd520_accessible(device))
            return -EIO;
        hd520_write(device, HD520_FORCEWAKE, FORCEWAKE_PUT);
        ret = hd520_wait(device, HD520_FORCEWAKE_ACK, 1, 0);
        if (ret)
            return ret;
        device->awake = false;
    }
    return 0;
}

/** @brief Release storage after explicit ring, scanout and mapping retirement. */
static void release(void *context)
{
    struct hd520_device *device = context;
    struct hd520_buffers *buffers = &device->buffers;
    drm_gem_object_put(buffers->source_bo);
    free_buffer(device, &buffers->probe);
    free_buffer(device, &buffers->scanout[1]);
    free_buffer(device, &buffers->scanout[0]);
    free_buffer(device, &buffers->fence);
    free_buffer(device, &buffers->ring);
    kernel_free(buffers->original_entries);
    kernel_free(device->display.firmware_entries);
    if (device->ggtt)
        pci_iounmap(device->pdev, (void *)device->ggtt);
    if (device->mmio)
        pci_iounmap(device->pdev, (void *)device->mmio);
    if (device->pdev && (device->mmio || device->ggtt))
        pci_release_region(device->pdev, 0);
    *device = (struct hd520_device){.front = -1, .back = -1};
}

int hd520_device_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    struct hd520_device *device = &hd520;
    (void)id;
    if (pdev->class >> 16 != 3)
        return -ENODEV;
    if (device->mmio || device->ggtt)
        return -EBUSY;

    const struct framebuffer *fb = framebuffer_get();
    uint64_t physical = fb->available && fb->pixels ? mm_virt_to_phys(fb->pixels) : 0;
    *device = (struct hd520_device){.pdev = pdev, .front = -1, .back = -1};
    uint32_t command = config(device, 4);
    device->command = (uint16_t)command;
    device->gttmmadr = pci_resource_start(pdev, 0);
    device->gmadr = bar(device, 0x18, 12);
    device->ggtt_bytes = ggtt_size(device);
    if (!physical || !device->gttmmadr || !device->gmadr ||
        physical < device->gmadr || physical - device->gmadr >= 128u * HD520_MIB ||
        !device->ggtt_bytes || !(command & PCI_MEMORY) ||
        !cache_line_supported(device) || check_power_capability(device, command)) {
        console_warn("[intel-hd520] firmware framebuffer or PCI configuration is unsupported\n");
        return -ENODEV;
    }
    int ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (ret) return ret;
    ret = module_add_resource(THIS_MODULE, quiesce, release, device);
    if (ret)
        return ret;
    const char *stage = "map GTTMMADR";
    ret = pci_request_region(pdev, 0, "i915");
    if (ret) return ret;
    device->mmio = pci_iomap(pdev, 0, REGISTER_BYTES);
    device->ggtt = pci_iomap_range(pdev, 0, GGTT_OFFSET, device->ggtt_bytes);
    if (!device->mmio || !device->ggtt) {
        if (!device->mmio && !device->ggtt) pci_release_region(pdev, 0);
        ret = -ENODEV;
        goto failed;
    }
    stage = "forcewake";
    ret = acquire_forcewake(device);
    if (ret)
        goto failed;
    stage = "firmware display";
    ret = hd520_display_probe(device, fb, physical);
    if (ret)
        goto failed;
    stage = "GGTT arena";
    ret = hd520_ggtt_prepare(device);
    if (ret)
        goto failed;

    stage = "DMA buffers";
    struct hd520_buffers *buffers = &device->buffers;
    ret = map_buffer(device, &buffers->ring_map, &buffers->ring);
    if (!ret)
        ret = map_buffer(device, &buffers->fence_map, &buffers->fence);
    if (!ret)
        ret = map_buffer(device, &buffers->scanout_map[0], &buffers->scanout[0]);
    if (!ret)
        ret = map_buffer(device, &buffers->scanout_map[1], &buffers->scanout[1]);
    if (ret)
        goto failed;
    stage = "BCS start";
    device->mastering = true;
    set_command(device, device->command | PCI_MASTER);
    if (!(config(device, 4) & PCI_MASTER)) {
        ret = -EIO;
        goto failed;
    }
    ret = hd520_blitter_start(device);
    if (ret)
        goto failed;
    stage = "BCS pixel self-test";
    ret = check_blitter(device);
    if (ret)
        goto failed;

    device->ready = true;
    console_info("[intel-hd520] %02x:%02x.%u firmware eDP %ux%u at %u Hz, BCS self-test passed\n",
                 pdev->bus->number, PCI_SLOT(pdev->devfn), PCI_FUNC(pdev->devfn), fb->width, fb->height, drm_mode_vrefresh(&device->display.mode));
    return 0;

failed:
    console_warn("[intel-hd520] probe stopped at %s (%d)\n", stage, ret);
    int stopped = quiesce(device);
    if (stopped) {
        console_error("[intel-hd520] retirement pending (%d); retaining DMA\n", stopped);
        return stopped;
    }
    release(device);
    return -ENODEV;
}

void hd520_device_stop(void)
{
    int ret = quiesce(&hd520);
    if (!ret)
        release(&hd520);
    else
        console_error("[intel-hd520] retirement pending (%d); retaining DMA\n", ret);
}

/** @brief Unpin the source after the engine has retired its last access. */
static int release_source(struct hd520_device *device)
{
    struct hd520_buffers *buffers = &device->buffers;
    int ret = hd520_ggtt_unmap(device, &buffers->source_map);
    if (!ret) {
        drm_gem_object_put(buffers->source_bo);
        buffers->source_bo = NULL;
    }
    return ret;
}

static int present_failed(struct hd520_device *device, int error)
{
    device->fault = true;
    device->back = -1;
    if (!device->blitter.pending)
        (void)release_source(device);
    int restored = hd520_display_restore(device);
    console_error("[intel-hd520] present failed (%d), firmware restore=%d\n", error, restored);
    return error;
}

/** @brief Pin the GEM source and submit a copy into a private back buffer. */
int hd520_present(struct hd520_device *device, struct drm_gem_object *bo, uint32_t pitch,
                  uint32_t index, struct framebuffer_damage rect)
{
    struct hd520_buffers *buffers = &device->buffers;
    if (!device->ready || device->fault)
        return -EIO;
    if (device->back >= 0 || buffers->source_bo || buffers->source_map.mapped)
        return -EBUSY;
    if (index >= 2 || (int)index == device->front)
        return -EINVAL;
    struct hd520_surface target = scanout(device, index);
    if ((pitch & 3) || pitch < target.width * 4 || pitch > target.pitch ||
        rect.x1 >= rect.x2 || rect.y1 >= rect.y2 ||
        rect.x2 > target.width || rect.y2 > target.height)
        return -EINVAL;
    uint32_t bytes = pitch * target.height;
    uint32_t pages = (bytes + HD520_PAGE - 1) / HD520_PAGE;
    struct drm_i915_gem_object *dma_obj = to_intel_bo(bo);
    dma_addr_t physical = dma_obj->dma_addr;
    const void *cpu = dma_obj->vaddr;
    if (!cpu || bytes > bo->size ||
        physical >= HD520_PHY_LIMIT || (uint64_t)pages * HD520_PAGE > HD520_PHY_LIMIT - physical)
        return -EINVAL;

    int ret = hd520_display_validate(device);
    if (!ret)
        ret = hd520_ggtt_check(device, &buffers->scanout_map[index]);
    if (ret)
        return present_failed(device, ret);
    drm_gem_object_get(bo);
    buffers->source_bo = bo;
    ret = hd520_ggtt_map(device, &buffers->source_map, physical, pages);
    if (ret)
        return present_failed(device, ret);
    hd520_cache_flush_rect(device, cpu, pitch, rect);
    struct hd520_surface source = {
        .address = buffers->source_map.address, .width = target.width,
        .height = target.height, .pitch = pitch, .bytes = bytes,
    };
    ret = hd520_blitter_submit(device, &source, &target, rect);
    if (ret)
        return present_failed(device, ret);
    device->back = (int)index;
    return 0;
}

/** @brief Advance the BCS copy and then the independent display flip. */
int hd520_present_poll(struct hd520_device *device)
{
    if (device->back < 0)
        return 0;
    if (!device->display.flip_pending) {
        int ret = hd520_blitter_poll(device);
        if (ret == -EAGAIN)
            return ret;
        if (!ret)
            ret = release_source(device);
        const struct hd520_mapping *target = &device->buffers.scanout_map[device->back];
        if (!ret)
            ret = hd520_ggtt_check(device, target);
        if (!ret)
            ret = hd520_display_flip(device, target->address);
        if (ret)
            return present_failed(device, ret);
    }
    int ret = hd520_display_poll(device);
    if (ret == -EAGAIN)
        return ret;
    if (ret)
        return present_failed(device, ret);
    device->front = device->back;
    device->back = -1;
    return 0;
}

/** @brief Prevent any delayed presentation from flipping after a VT handoff. */
int hd520_present_cancel(struct hd520_device *device)
{
    device->back = -1;
    int display_ret = hd520_display_restore(device);
    int ret = hd520_blitter_drain(device);
    if (!ret)
        ret = release_source(device);
    return display_ret ? display_ret : ret;
}

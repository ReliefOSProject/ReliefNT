/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/video/drm/intel/hd520.h"
#include <reliefnt/console.h>
#include <reliefnt/power.h>
#include <reliefnt/time.h>

extern const struct drm_driver intel_hd520_driver;

#define WIDTH 64u
#define HEIGHT 64u
#define PITCH (WIDTH * 4)
#define BYTES (PITCH * HEIGHT)
#define GTTMMADR 0xf0000000u
#define GMADR 0xe0000000u
#define MASK 0xffffffu
#define BCS_TAIL 0x22030u
#define BCS_HEAD 0x22034u
#define BCS_START 0x22038u
#define BCS_CONTROL 0x2203cu
#define BCS_MODE 0x2209cu
#define BCS_IDLE (1u << 9)
#define FRAME_COUNT 0x70040u
#define PLANE_SURFACE 0x7019cu
#define PLANE_LIVE 0x701acu
#define REG(offset) regs[(offset) / 4]

struct drm_bo { uint32_t refs; };
static struct drm_bo bo = {1};
static uint32_t pixels[WIDTH * HEIGHT];
static uint32_t regs[2 * HD520_MIB / 4];
static uint64_t ggtt[2 * HD520_MIB / 8];
static uint32_t clock_count, frame_ticks, wakeups, frees, pci_command;
static uint64_t next_dma, ticks;
static bool copy_allowed, latch_allowed;

const struct framebuffer *framebuffer_get(void) { abort(); }
uint64_t mm_virt_to_phys(const void *pointer) { (void)pointer; abort(); }
void *mm_phys_to_virt(uint64_t physical) { return physical == HD520_PAGE ? pixels : NULL; }
void *kernel_malloc(size_t bytes) { return malloc(bytes); }
void kernel_free(void *memory) { free(memory); }
void console_log(enum console_log_level level, const char *format, ...)
{ (void)level; (void)format; }
uint64_t time_uptime_us(void) { return 1234567; }
uint64_t time_ticks(void) { return ticks; }
uint32_t kernel_wait_queue_wake_all(struct kernel_wait_queue *queue)
{ (void)queue; return ++wakeups; }
void drm_bo_get(struct drm_bo *buffer) { ++buffer->refs; }
void drm_bo_put(struct drm_bo *buffer) { if (buffer) assert(buffer->refs-- > 1); }
uint64_t drm_bo_size(const struct drm_bo *buffer) { assert(buffer == &bo); return BYTES; }
uint64_t drm_bo_page_physical(const struct drm_bo *buffer, uint64_t offset)
{ assert(buffer == &bo && offset == 0); return HD520_PAGE; }
struct drm_bo *drm_bo_lookup_handle_get(struct drm_file *file, uint32_t handle)
{ (void)file; assert(handle == 1); drm_bo_get(&bo); return &bo; }

int user_copy_to_task(struct task *task, uint64_t address, const void *source, uint64_t bytes)
{
    (void)task;
    if (!address)
        return -EFAULT;
    memcpy((void *)(uintptr_t)address, source, bytes);
    return 0;
}

int user_copy_from_task(struct task *task, void *target, uint64_t address, uint64_t bytes)
{
    (void)task;
    memcpy(target, (const void *)(uintptr_t)address, bytes);
    return 0;
}

int pci_find_device(uint16_t vendor, uint16_t device, struct pci_device *out)
{ assert(vendor == 0x8086 && device == 0x1916 && out); return -ENODEV; }
uint32_t pci_config_read32(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset)
{
    assert(bus == 0 && slot == 2 && function == 0);
    switch (offset) {
    case 0: return 0x19168086;
    case 4: return pci_command;
    case 0x10: return GTTMMADR | 4;
    case 0x18: return GMADR | 12;
    case 0x50: return 1u << 6;
    default: return 0;
    }
}
void pci_config_write16(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset, uint16_t value)
{ assert(bus == 0 && slot == 2 && function == 0 && offset == 4); pci_command = value; }
void *pci_map_hd520_gttmmadr(const struct pci_device *pci, uint32_t offset, uint32_t bytes)
{ (void)pci; (void)offset; (void)bytes; abort(); }
void pci_unmap_mmio(void *address, uint64_t size)
{ assert((address == regs && size == sizeof(regs)) || (address == ggtt && size == sizeof(ggtt))); }

int dma_buffer_alloc(struct dma_buffer *dma, size_t size, uint64_t mask)
{
    assert(!dma->cpu && size % HD520_PAGE == 0 && next_dma + size - 1 <= mask);
    dma->cpu = calloc(1, size);
    assert(dma->cpu);
    dma->physical = next_dma;
    dma->capacity = size;
    dma->pages = size / HD520_PAGE;
    next_dma += size;
    return 0;
}

int dma_buffer_free(struct dma_buffer *dma)
{
    if (dma->cpu) {
        free(dma->cpu);
        ++frees;
    }
    *dma = (struct dma_buffer){0};
    return 0;
}

static void complete_copy(void)
{
    const struct hd520_buffers *buffers = &hd520.buffers;
    const uint32_t *stream = (const void *)((const char *)buffers->ring.cpu + REG(BCS_HEAD));
    assert(stream[0] == 0x54f00008u);
    uint32_t first = stream[2], last = stream[3];
    assert(first == stream[6] && stream[5] == 0 && stream[9] == 0);
    assert(ggtt[stream[8] / HD520_PAGE] == (HD520_PAGE | 1u));
    unsigned index = stream[4] == buffers->scanout_map[0].address ? 0 : 1;
    assert(stream[4] == buffers->scanout_map[index].address);
    assert(ggtt[stream[4] / HD520_PAGE] == (buffers->scanout[index].physical | 1u));
    uint8_t *target = buffers->scanout[index].cpu;
    unsigned x = first & 0xffffu, end_x = last & 0xffffu;
    for (unsigned y = first >> 16; y < last >> 16; ++y)
        memcpy(target + y * (stream[1] & 0xffffu) + x * 4,
               (uint8_t *)pixels + y * stream[7] + x * 4, (end_x - x) * 4);
    assert(stream[10] == 0x13044003u && stream[11] == (buffers->fence_map.address | 4u));
    assert(ggtt[buffers->fence_map.address / HD520_PAGE] == (buffers->fence.physical | 1u));
    *(uint64_t *)buffers->fence.cpu = (uint64_t)stream[13] | ((uint64_t)stream[14] << 32);
    REG(BCS_HEAD) = REG(BCS_TAIL);
    REG(BCS_MODE) |= BCS_IDLE;
}

bool power_acpi_pm_timer_read(uint32_t *count, uint32_t *mask)
{
    const uint32_t step = 512;
    clock_count = (clock_count + step) & MASK;
    frame_ticks += step;
    if (frame_ticks >= ACPI_PM_TIMER_HZ / 60) {
        frame_ticks -= ACPI_PM_TIMER_HZ / 60;
        ++REG(FRAME_COUNT);
        if (latch_allowed)
            REG(PLANE_LIVE) = REG(PLANE_SURFACE);
    }
    if (REG(BCS_MODE) >> 16)
        REG(BCS_MODE) = (REG(BCS_MODE) & 0x1ff) | BCS_IDLE;
    if (copy_allowed && (REG(BCS_CONTROL) & 1) && REG(BCS_HEAD) != REG(BCS_TAIL))
        complete_copy();
    *count = clock_count;
    *mask = MASK;
    return true;
}

static void map_dma(struct hd520_mapping *mapping, struct dma_buffer *dma)
{
    assert(!dma_buffer_alloc(dma, mapping->pages * HD520_PAGE, UINT32_MAX));
    assert(!hd520_ggtt_map(&hd520, mapping, dma->physical, dma->pages));
}

static void setup(void)
{
    assert(bo.refs == 1 && !hd520.mmio);
    memset(regs, 0, sizeof(regs));
    memset(ggtt, 0, sizeof(ggtt));
    clock_count = MASK - 90000;
    ticks = 0;
    frame_ticks = 0;
    frees = wakeups = 0;
    latch_allowed = copy_allowed = true;
    next_dma = 0x100000;
    pci_command = 6;
    hd520 = (struct hd520_device){
        .pci = {.bus = 0, .slot = 2}, .mmio = regs, .ggtt = ggtt,
        .gttmmadr = GTTMMADR, .gmadr = GMADR, .ggtt_bytes = sizeof(ggtt),
        .front = -1, .back = -1,
    };
    const struct framebuffer fb = {
        .available = true, .backend = FRAMEBUFFER_BACKEND_BOOT, .bpp = 32, .bytes_per_pixel = 4,
        .type = MULTIBOOT2_FRAMEBUFFER_TYPE_RGB, .pitch = PITCH, .width = WIDTH, .height = HEIGHT,
        .red_field_position = 16, .green_field_position = 8,
        .red_mask_size = 8, .green_mask_size = 8, .blue_mask_size = 8,
    };
    REG(0x45400) = 1u << 28;
    REG(0x70180) = 0x84000000u;
    REG(0x70188) = PITCH / 64;
    REG(0x70190) = REG(0x6001c) = (63u << 16) | 63;
    REG(0x7f008) = 0xc0000000u;
    REG(0x6f400) = 0x82014000u;
    REG(0x6f000) = REG(0x6f00c) = (79u << 16) | 63;
    REG(0x6f008) = REG(0x6f014) = (74u << 16) | 69;
    for (unsigned i = 0; i < BYTES / HD520_PAGE; ++i)
        ggtt[i] = (0x500000 + i * HD520_PAGE) | 1u;
    REG(HD520_FORCEWAKE_ACK) = 1;
    assert(!hd520_display_probe(&hd520, &fb, GMADR));
    assert(hd520.display.mode.vrefresh == 60 && clock_count < 90000);
    assert(hd520.display.mode.flags == (DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC));

    ggtt[128 * HD520_MIB / HD520_PAGE] = 0x800001;
    assert(!hd520_ggtt_prepare(&hd520));
    struct hd520_buffers *buffers = &hd520.buffers;
    assert(buffers->ring_map.address > 128 * HD520_MIB);
    map_dma(&buffers->ring_map, &buffers->ring);
    map_dma(&buffers->fence_map, &buffers->fence);
    for (unsigned i = 0; i < 2; ++i)
        map_dma(&buffers->scanout_map[i], &buffers->scanout[i]);
    assert(!hd520_blitter_start(&hd520));
    REG(BCS_MODE) = BCS_IDLE;
    hd520.ready = true;
}

static void finish_frame(void)
{
    for (unsigned i = 0; hd520.back >= 0 && i < 2048; ++i)
        (void)intel_hd520_driver.retire(2);
    assert(hd520.back == -1);
}

static void test_kms(void)
{
    setup();
    struct drm_file file = {0};
    uint32_t created = 0, connector = 1;
    /* Xorg tests 32bpp by creating a framebuffer at the minimum size. */
    struct drm_mode_card_res res = {0};
    assert(!intel_hd520_driver.kms_ioctl(NULL, &file, DRM_IOCTL_MODE_GETRESOURCES, &res, &created));
    struct drm_mode_fb_cmd probe = {
        .width = res.min_width, .height = res.min_height, .pitch = res.min_width * 4,
        .bpp = 32, .depth = 24, .handle = 1,
    };
    assert(!intel_hd520_driver.dumb_init(&bo, probe.width, probe.height, probe.bpp, probe.pitch));
    assert(!intel_hd520_driver.kms_ioctl(NULL, &file, DRM_IOCTL_MODE_ADDFB, &probe, &created));
    assert(!intel_hd520_driver.kms_ioctl(NULL, &file, DRM_IOCTL_MODE_RMFB, &probe.fb_id, &created));

    struct drm_mode_fb_cmd fb = {.width = WIDTH, .height = HEIGHT, .pitch = PITCH,
                               .bpp = 32, .depth = 24, .handle = 1};
    assert(!intel_hd520_driver.kms_ioctl(NULL, &file, DRM_IOCTL_MODE_ADDFB, &fb, &created));
    assert(created == fb.fb_id);
    struct drm_mode_crtc crtc = {
        .crtc_id = 3, .fb_id = fb.fb_id, .mode_valid = 1, .mode = hd520.display.mode,
        .count_connectors = 1, .set_connectors_ptr = (uintptr_t)&connector,
    };
    pixels[0] = 5;
    assert(!intel_hd520_driver.kms_ioctl(NULL, &file, DRM_IOCTL_MODE_SETCRTC, &crtc, &created));
    assert(hd520.front == 0 && bo.refs == 2 && ((uint32_t *)hd520.buffers.scanout[0].cpu)[0] == 5);
    struct drm_clip_rect clip = {0, 0, 1, 1};
    struct drm_mode_fb_dirty_cmd dirty = {.fb_id = fb.fb_id, .num_clips = 1, .clips_ptr = (uintptr_t)&clip};
    pixels[0] = 6;
    assert(!intel_hd520_driver.kms_ioctl(NULL, &file, DRM_IOCTL_MODE_DIRTYFB, &dirty, &created));
    assert(hd520.back < 0 && intel_hd520_driver.retire(2) == 1 && bo.refs == 3);
    finish_frame();
    assert(hd520.front == 1 && bo.refs == 2 && ((uint32_t *)hd520.buffers.scanout[1].cpu)[0] == 6);

    pixels[1] = 7;
    clip = (struct drm_clip_rect){1, 0, 2, 1};
    assert(!intel_hd520_driver.kms_ioctl(NULL, &file, DRM_IOCTL_MODE_DIRTYFB, &dirty, &created));
    assert(intel_hd520_driver.retire(2) == 1);
    finish_frame();
    assert(hd520.front == 0 && !memcmp(hd520.buffers.scanout[0].cpu, pixels, 8));

    struct drm_mode_crtc_page_flip flip = {
        .crtc_id = 3, .fb_id = fb.fb_id, .flags = DRM_MODE_PAGE_FLIP_EVENT, .user_data = 42,
    };
    assert(!intel_hd520_driver.kms_ioctl(NULL, &file, DRM_IOCTL_MODE_PAGE_FLIP, &flip, &created));
    assert(!intel_hd520_driver.events_pending(&file));
    assert(intel_hd520_driver.kms_ioctl(NULL, &file, DRM_IOCTL_MODE_PAGE_FLIP, &flip, &created) == -EBUSY);
    finish_frame();
    struct drm_event_vblank event;
    assert(wakeups == 1 && intel_hd520_driver.events_pending(&file));
    assert(intel_hd520_driver.events_read(NULL, &file, 0, sizeof(event)) == -EFAULT);
    assert(intel_hd520_driver.events_read(NULL, &file, (uintptr_t)&event, sizeof(event)) == sizeof(event));
    assert(event.base.type == DRM_EVENT_FLIP_COMPLETE && event.user_data == 42 &&
           event.sequence == hd520.display.latched_frame && event.crtc_id == 3);
    assert(!intel_hd520_driver.kms_ioctl(NULL, &file, DRM_IOCTL_MODE_DIRTYFB, &dirty, &created));
    assert(intel_hd520_driver.retire(2) == 1 && hd520.blitter.pending);
    intel_hd520_driver.kms_vt_release();
    assert(intel_hd520_driver.retire(2) == 0 && !hd520.blitter.pending);
    assert(!intel_hd520_driver.kms_active() && REG(PLANE_LIVE) == 0);
    intel_hd520_driver.kms_file_release(&file);
    hd520_device_stop();
    assert(frees == 4 && bo.refs == 1 && ggtt[0] == 0x500001 && !hd520.mmio);
}

static void test_retirement(void)
{
    struct framebuffer_damage full = {.x2 = WIDTH, .y2 = HEIGHT};
    setup();
    copy_allowed = false;
    assert(!hd520_present(&hd520, &bo, PITCH, 0, full));
    finish_frame();
    assert(hd520.fault && hd520.blitter.pending && hd520.buffers.source_map.mapped && bo.refs == 2);
    hd520_device_stop();
    assert(hd520.mmio && !frees && bo.refs == 2);
    copy_allowed = true;
    uint32_t count, mask;
    assert(power_acpi_pm_timer_read(&count, &mask));
    hd520_device_stop();
    assert(!hd520.mmio && frees == 4 && bo.refs == 1);

    setup();
    assert(!hd520_present(&hd520, &bo, PITCH, 0, full));
    finish_frame();
    assert(hd520.front == 0 && REG(PLANE_LIVE) != 0);
    latch_allowed = false;
    assert(!hd520_present(&hd520, &bo, PITCH, 1, full));
    finish_frame();
    assert(hd520.fault && hd520.display.flip_pending && bo.refs == 1);
    hd520_device_stop();
    assert(!hd520.blitter.claimed && hd520.mmio && !frees && hd520.buffers.scanout_map[0].mapped);
    latch_allowed = true;
    hd520_device_stop();
    assert(!hd520.mmio && frees == 4);
}

int main(void)
{
    struct hd520_deadline deadline = hd520_deadline(1000);
    ticks = deadline.tick;
    assert(!hd520_poll(&deadline));
    struct pci_device absent;
    assert(intel_hd520_driver.start(&absent) == -ENODEV);
    test_kms();
    test_retirement();
    puts("intel-hd520: firmware clock, DRM damage and events, BCS and display retirement passed");
    return 0;
}

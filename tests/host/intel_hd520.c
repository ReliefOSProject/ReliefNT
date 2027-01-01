/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/gpu/drm/i915/kms.c"
#include <reliefnt/console.h>
#include <reliefnt/time.h>

#define WIDTH 64u
#define HEIGHT 64u
#define PITCH (WIDTH * 4)
#define BYTES (PITCH * HEIGHT)
#define GTTMMADR 0xf0000000u
#define GMADR 0xe0000000u
#define CLOCK_STEP_NS 143000u
#define FRAME_PERIOD_NS (1000000000u / 60)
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

static uint32_t pixels[WIDTH * HEIGHT];
static struct drm_i915_gem_object bo = {
    .base = {.refcount = KREF_INIT(1), .size = BYTES, .resv = &bo.base._resv},
    .vaddr = pixels, .dma_addr = HD520_PAGE,
};
static struct pci_dev pci;
static uint32_t regs[2 * HD520_MIB / 4];
static uint64_t ggtt[2 * HD520_MIB / 8];
static uint32_t frame_time_ns, frees, pci_command;
static uint64_t next_dma, monotonic_ns;
static struct drm_pending_event *sent_event;
static bool work_scheduled;
struct workqueue_struct *system_wq;
static bool copy_allowed, latch_allowed;

void *kernel_malloc(size_t bytes) { return malloc(bytes); }
void kernel_free(void *memory) { free(memory); }
void console_log(enum console_log_level level, const char *format, ...)
{ (void)level; (void)format; }
uint64_t time_uptime_us(void) { return monotonic_ns / 1000; }
void drm_gem_object_free(struct kref *ref) { (void)ref; abort(); }

int pci_read_config_dword(const struct pci_dev *dev, int offset, u32 *value)
{
    assert(dev == &pci);
    switch (offset) {
    case 0: *value = 0x19168086; break;
    case 4: *value = pci_command; break;
    case 0x10: *value = GTTMMADR | 4; break;
    case 0x18: *value = GMADR | 12; break;
    case 0x50: *value = 1u << 6; break;
    default: *value = 0; break;
    }
    return 0;
}

int pci_write_config_word(const struct pci_dev *dev, int offset, u16 value)
{
    assert(dev == &pci && offset == 4);
    pci_command = value;
    return 0;
}

void pci_iounmap(struct pci_dev *dev, void *address)
{ assert(dev == &pci && (address == regs || address == ggtt)); }
void pci_release_region(struct pci_dev *dev, int bar)
{ assert(dev == &pci && bar == 0); }

void dma_free_coherent(struct device *dev, size_t bytes, void *cpu, dma_addr_t handle)
{
    assert(dev == &pci.dev && bytes && handle);
    free(cpu);
    ++frees;
}

bool queue_delayed_work_on(int cpu, struct workqueue_struct *queue,
                           struct delayed_work *work, unsigned long delay)
{
    (void)cpu;
    assert(queue == system_wq && work == &hd520.retire_work && delay == 0);
    work_scheduled = true;
    return true;
}

struct dma_fence *dma_resv_iter_first_unlocked(struct dma_resv_iter *it)
{
    assert(it->obj == bo.base.resv && it->usage == DMA_RESV_USAGE_WRITE);
    return NULL;
}

void dma_fence_release(struct kref *ref) { (void)ref; abort(); }

void drm_send_event(struct drm_device *dev, struct drm_pending_event *event)
{
    assert(dev && event && !sent_event);
    sent_event = event;
}

void drm_mode_object_get(struct drm_mode_object *object) { kref_get(&object->refcount); }
void drm_mode_object_put(struct drm_mode_object *object)
{
    /* The caller's reference keeps the modeled framebuffer alive. */
    assert(kref_read(&object->refcount) > 1);
    assert(!kref_put(&object->refcount, NULL));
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
    assert(ggtt[stream[4] / HD520_PAGE] == (buffers->scanout[index].dma_addr | 1u));
    uint8_t *target = buffers->scanout[index].cpu;
    unsigned x = first & 0xffffu, end_x = last & 0xffffu;
    for (unsigned y = first >> 16; y < last >> 16; ++y)
        memcpy(target + y * (stream[1] & 0xffffu) + x * 4,
               (uint8_t *)pixels + y * stream[7] + x * 4, (end_x - x) * 4);
    assert(stream[10] == 0x13044003u && stream[11] == (buffers->fence_map.address | 4u));
    assert(ggtt[buffers->fence_map.address / HD520_PAGE] == (buffers->fence.dma_addr | 1u));
    *(uint64_t *)buffers->fence.cpu = (uint64_t)stream[13] | ((uint64_t)stream[14] << 32);
    REG(BCS_HEAD) = REG(BCS_TAIL);
    REG(BCS_MODE) |= BCS_IDLE;
}

int time_clock_get(int clockid, struct linux_timespec *now)
{
    assert(clockid == LINUX_CLOCK_MONOTONIC);
    monotonic_ns += CLOCK_STEP_NS;
    frame_time_ns += CLOCK_STEP_NS;
    if (frame_time_ns >= FRAME_PERIOD_NS) {
        frame_time_ns -= FRAME_PERIOD_NS;
        ++REG(FRAME_COUNT);
        if (latch_allowed)
            REG(PLANE_LIVE) = REG(PLANE_SURFACE);
    }
    if (REG(BCS_MODE) >> 16)
        REG(BCS_MODE) = (REG(BCS_MODE) & 0x1ff) | BCS_IDLE;
    if (copy_allowed && (REG(BCS_CONTROL) & 1) && REG(BCS_HEAD) != REG(BCS_TAIL))
        complete_copy();
    *now = (struct linux_timespec){
        .tv_sec = monotonic_ns / 1000000000, .tv_nsec = monotonic_ns % 1000000000,
    };
    return 0;
}

static void map_dma(struct hd520_mapping *mapping, struct hd520_buffer *buffer)
{
    size_t bytes = mapping->pages * HD520_PAGE;
    buffer->cpu = calloc(1, bytes);
    assert(buffer->cpu);
    buffer->dma_addr = next_dma;
    buffer->size = bytes;
    next_dma += bytes;
    assert(!hd520_ggtt_map(&hd520, mapping, buffer->dma_addr, mapping->pages));
}

static void setup(void)
{
    assert(kref_read(&bo.base.refcount) == 1 && !hd520.mmio);
    memset(regs, 0, sizeof(regs));
    memset(ggtt, 0, sizeof(ggtt));
    monotonic_ns = frame_time_ns = frees = 0;
    sent_event = NULL;
    work_scheduled = false;
    latch_allowed = copy_allowed = true;
    next_dma = 0x100000;
    pci_command = 6;
    hd520 = (struct hd520_device){
        .pdev = &pci, .mmio = regs, .ggtt = ggtt,
        .gttmmadr = GTTMMADR, .gmadr = GMADR, .ggtt_bytes = sizeof(ggtt),
        .front = -1, .back = -1,
    };
    const struct framebuffer fb = {
        .available = true, .bpp = 32, .bytes_per_pixel = 4,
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
    assert(drm_mode_vrefresh(&hd520.display.mode) == 60);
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
        (void)retire(NULL, 2);
    assert(hd520.back == -1);
}

static void test_kms(void)
{
    setup();
    struct drm_device dev = {0};
    struct drm_framebuffer fb = {
        .width = WIDTH, .height = HEIGHT, .pitches = {PITCH},
        .base = {.refcount = KREF_INIT(1)}, .obj = {&bo.base},
    };
    struct drm_plane plane = {0};
    struct drm_crtc crtc = {.dev = &dev, .primary = &plane};
    struct drm_crtc_state cs = {.active = true, .enable = true, .mode = hd520.display.mode};
    struct drm_plane_state ps = {.crtc = &crtc, .fb = &fb};
    struct __drm_crtcs_state crtcs[] = {{.ptr = &crtc, .new_state = &cs}};
    struct __drm_planes_state planes[] = {{.ptr = &plane, .new_state = &ps}};
    struct drm_atomic_state state = {.dev = &dev, .crtcs = crtcs, .planes = planes};

    pixels[0] = 5;
    intel_crtc_atomic_flush(&crtc, &state);
    assert(hd520.front == 0 && drm_framebuffer_read_refcount(&fb) == 2);
    assert(((uint32_t *)hd520.buffers.scanout[0].cpu)[0] == 5);
    struct drm_clip_rect clip = {0, 0, 1, 1};
    pixels[0] = 6;
    assert(!dirty(&fb, NULL, 0, 0, &clip, 1) && work_scheduled);
    assert(hd520.back < 0 && retire(NULL, 2) == 1);
    assert(kref_read(&bo.base.refcount) == 2);
    finish_frame();
    assert(hd520.front == 1 && kref_read(&bo.base.refcount) == 1);
    assert(((uint32_t *)hd520.buffers.scanout[1].cpu)[0] == 6);

    pixels[1] = 7;
    clip = (struct drm_clip_rect){1, 0, 2, 1};
    assert(!dirty(&fb, NULL, 0, 0, &clip, 1) && retire(NULL, 2) == 1);
    finish_frame();
    assert(hd520.front == 0 && !memcmp(hd520.buffers.scanout[0].cpu, pixels, 8));

    struct drm_pending_vblank_event event = {.event.vbl = {
        .base.type = DRM_EVENT_FLIP_COMPLETE, .user_data = 42,
    }};
    cs.event = &event;
    intel_crtc_atomic_flush(&crtc, &state);
    assert(sent_event == &event.base && !cs.event && hd520.back < 0);
    assert(event.event.vbl.user_data == 42 && event.event.vbl.sequence == hd520.display.latched_frame);
    assert(!dirty(&fb, NULL, 0, 0, &clip, 1) && retire(NULL, 2) == 1 && hd520.blitter.pending);
    cs.active = cs.enable = false;
    intel_crtc_atomic_flush(&crtc, &state);
    assert(retire(NULL, 2) == 0 && !hd520.blitter.pending);
    assert(!output.active && REG(PLANE_LIVE) == 0 && drm_framebuffer_read_refcount(&fb) == 1);
    hd520_device_stop();
    assert(frees == 4 && kref_read(&bo.base.refcount) == 1 && ggtt[0] == 0x500001 && !hd520.mmio);
}

static void test_retirement(void)
{
    struct framebuffer_damage full = {.x2 = WIDTH, .y2 = HEIGHT};
    setup();
    copy_allowed = false;
    assert(!hd520_present(&hd520, &bo.base, PITCH, 0, full));
    finish_frame();
    assert(hd520.fault && hd520.blitter.pending && hd520.buffers.source_map.mapped && kref_read(&bo.base.refcount) == 2);
    hd520_device_stop();
    assert(hd520.mmio && !frees && kref_read(&bo.base.refcount) == 2);
    copy_allowed = true;
    struct linux_timespec now;
    assert(!time_clock_get(LINUX_CLOCK_MONOTONIC, &now));
    hd520_device_stop();
    assert(!hd520.mmio && frees == 4 && kref_read(&bo.base.refcount) == 1);

    setup();
    assert(!hd520_present(&hd520, &bo.base, PITCH, 0, full));
    finish_frame();
    assert(hd520.front == 0 && REG(PLANE_LIVE) != 0);
    latch_allowed = false;
    assert(!hd520_present(&hd520, &bo.base, PITCH, 1, full));
    finish_frame();
    assert(hd520.fault && hd520.display.flip_pending && kref_read(&bo.base.refcount) == 1);
    hd520_device_stop();
    assert(!hd520.blitter.claimed && hd520.mmio && !frees && hd520.buffers.scanout_map[0].mapped);
    latch_allowed = true;
    hd520_device_stop();
    assert(!hd520.mmio && frees == 4);
}

int main(void)
{
    struct hd520_deadline deadline = hd520_deadline(1000);
    monotonic_ns = deadline.expires;
    assert(!hd520_poll(&deadline));
    test_kms();
    test_retirement();
    puts("intel-hd520: monotonic clock, DRM damage and events, BCS and display retirement passed");
    return 0;
}

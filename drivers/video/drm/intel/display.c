/* SPDX-License-Identifier: Apache-2.0 */
/* Adapted from XJ380m-gpu intel/intel_skylake_display.cpp at 339e78b.
 * Skylake PRM Vol. 2c, Primary Plane and Transcoder registers.
 */
#include "hd520.h"
#include <reliefnt/heap.h>
#include <reliefnt/power.h>
#include <reliefnt/text_stream.h>

#define DISPLAY_ENABLE (1u << 31)
#define POWER_WELL_1 (1u << 28)
#define POWER_WELL_2 (1u << 30)
#define POWER_WELLS 0x45400u
#define POWER_DC_STATE 0x45504u
#define PLANE_CONTROL 0x70180u
#define PLANE_STRIDE 0x70188u
#define PLANE_POSITION 0x7018cu
#define PLANE_SIZE 0x70190u
#define PLANE_SURFACE 0x7019cu
#define PLANE_OFFSET 0x701a4u
#define PLANE_LIVE 0x701acu
#define FRAME_COUNT 0x70040u
#define CURSOR_CONTROL 0x70080u
#define PIPE_SOURCE 0x6001cu
#define PIPE_SCALER 0x68180u
#define PIPE_STEP 0x1000u
#define FBC_CONTROL 0x43208u
#define PSR_CONTROL 0x6f800u
#define PSR_STATUS 0x6f840u
#define EDP_TIMINGS 0x6f000u
#define EDP_DDI 0x6f400u
#define EDP_CONF 0x7f008u
#define EDP_CONF_ACTIVE ((1u << 31) | (1u << 30))
#define EDP_CONF_INTERLACE (3u << 21)
#define RCS_CONTROL 0x203cu

/** @brief Verify the display power wells before touching gated pipe registers. */
static bool powered(const struct hd520_device *device, uint32_t power)
{
    uint32_t current = hd520_read(device, POWER_WELLS);
    return (current & POWER_WELL_1) &&
           current != UINT32_MAX && (current & (POWER_WELL_1 | POWER_WELL_2)) == power &&
           !(hd520_read(device, POWER_DC_STATE) & 3);
}

/** @brief Admit the firmware's linear Pipe A plane and check other display owners. */
static bool plane_matches(const struct hd520_device *device)
{
    const struct hd520_display *display = &device->display;
    uint32_t width = display->mode.hdisplay - 1u;
    uint32_t height = display->mode.vdisplay - 1u;
    if (!powered(device, display->power) ||
        hd520_read(device, PLANE_CONTROL) != display->plane ||
        hd520_read(device, PLANE_STRIDE) != display->pitch / 64 ||
        hd520_read(device, PLANE_SIZE) != ((height << 16) | width) ||
        hd520_read(device, PIPE_SOURCE) != ((width << 16) | height) ||
        hd520_read(device, PLANE_POSITION) || hd520_read(device, PLANE_OFFSET) ||
        (hd520_read(device, FBC_CONTROL) & DISPLAY_ENABLE) ||
        (hd520_read(device, PSR_CONTROL) & (3u << 30)) ||
        (hd520_read(device, PSR_STATUS) & (7u << 29)) ||
        (hd520_read(device, PIPE_SCALER) & DISPLAY_ENABLE) ||
        (hd520_read(device, PIPE_SCALER + 0x100) & DISPLAY_ENABLE) ||
        (hd520_read(device, RCS_CONTROL) & 1) ||
        (hd520_read(device, EDP_CONF) & (EDP_CONF_ACTIVE | EDP_CONF_INTERLACE)) != EDP_CONF_ACTIVE ||
        hd520_read(device, EDP_DDI) != display->ddi)
        return false;

    unsigned pipes = display->power & POWER_WELL_2 ? 3 : 1;
    for (unsigned pipe = 0; pipe < pipes; ++pipe) {
        uint32_t offset = pipe * PIPE_STEP;
        if ((hd520_read(device, CURSOR_CONTROL + offset) & 0x3f) ||
            (hd520_read(device, PLANE_CONTROL + offset + 0x100) & DISPLAY_ENABLE) ||
            (hd520_read(device, PLANE_CONTROL + offset + 0x200) & DISPLAY_ENABLE) ||
            (pipe && (hd520_read(device, PLANE_CONTROL + offset) & DISPLAY_ENABLE)))
            return false;
        if (pipes > 1) {
            uint32_t srd = 0x60800u + offset;
            if ((hd520_read(device, srd) & (3u << 30)) ||
                (hd520_read(device, srd + 0x40) & (7u << 29)))
                return false;
        }
    }
    for (unsigned i = 0; i < 6; ++i)
        if (hd520_read(device, EDP_TIMINGS + i * 4) != display->timings[i])
            return false;
    return true;
}

/** @brief Observe a new frame and its live plane address in one sample. */
static int sample_frame(const struct hd520_device *device, uint32_t address,
                        uint32_t previous, uint32_t *frame)
{
    if (!powered(device, device->display.power))
        return -EIO;
    uint32_t current = hd520_read(device, FRAME_COUNT);
    if (current != previous && (hd520_read(device, PLANE_LIVE) & HD520_SURFACE_MASK) == address &&
        hd520_read(device, FRAME_COUNT) == current) {
        *frame = current;
        return 0;
    }
    return -EAGAIN;
}

/** @brief Wait for a frame boundary while sampling the inherited mode at probe. */
static int wait_frame(const struct hd520_device *device, uint32_t address,
                      uint32_t previous, uint32_t *frame)
{
    struct hd520_deadline deadline = hd520_deadline(HD520_TIMEOUT_US);
    int ret;
    while ((ret = sample_frame(device, address, previous, frame)) == -EAGAIN)
        if (!hd520_poll(&deadline))
            return -ETIMEDOUT;
    return ret;
}

/** @brief Read the eDP timings and estimate the pixel clock from real scanout. */
static int read_mode(struct hd520_device *device, uint32_t width, uint32_t height,
                     uint32_t address)
{
    struct hd520_display *display = &device->display;
    for (unsigned i = 0; i < 6; ++i)
        display->timings[i] = hd520_read(device, EDP_TIMINGS + i * 4);
    const uint32_t *t = display->timings;
    struct drm_mode_modeinfo mode = {
        .hdisplay = (t[0] & 0x1fff) + 1, .htotal = ((t[0] >> 16) & 0x1fff) + 1,
        .hsync_start = (t[2] & 0x1fff) + 1, .hsync_end = ((t[2] >> 16) & 0x1fff) + 1,
        .vdisplay = (t[3] & 0x1fff) + 1, .vtotal = ((t[3] >> 16) & 0x1fff) + 1,
        .vsync_start = (t[5] & 0x1fff) + 1, .vsync_end = ((t[5] >> 16) & 0x1fff) + 1,
        .flags = (display->ddi & (1u << 16) ? DRM_MODE_FLAG_PHSYNC : DRM_MODE_FLAG_NHSYNC) |
                 (display->ddi & (1u << 17) ? DRM_MODE_FLAG_PVSYNC : DRM_MODE_FLAG_NVSYNC),
        .type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
    };
    if (mode.hdisplay != width || mode.vdisplay != height ||
        mode.hdisplay > mode.hsync_start || mode.hsync_start >= mode.hsync_end ||
        mode.hsync_end > mode.htotal || mode.vdisplay > mode.vsync_start ||
        mode.vsync_start >= mode.vsync_end || mode.vsync_end > mode.vtotal)
        return -EOPNOTSUPP;
    display->mode = mode;
    if (!plane_matches(device))
        return -EOPNOTSUPP;
    uint32_t first_frame, second_frame, start, end, start_mask, end_mask;
    int ret = wait_frame(device, address, hd520_read(device, FRAME_COUNT), &first_frame);
    if (ret)
        return ret;
    /* Built-in DRM can probe with interrupts masked and before TSC calibration. */
    if (!power_acpi_pm_timer_read(&start, &start_mask))
        return -EOPNOTSUPP;
    ret = wait_frame(device, address, first_frame, &second_frame);
    if (ret)
        return ret;
    if (!power_acpi_pm_timer_read(&end, &end_mask) || start_mask != end_mask ||
        second_frame - first_frame != 1u)
        return -EOPNOTSUPP;
    uint32_t period = (end - start) & start_mask;
    if (period < ACPI_PM_TIMER_HZ / 250u || period > ACPI_PM_TIMER_HZ / 20u)
        return -EOPNOTSUPP;
    display->mode.clock = ((uint64_t)mode.htotal * mode.vtotal * ACPI_PM_TIMER_HZ +
                           (uint64_t)period * 500u) / ((uint64_t)period * 1000u);
    display->mode.vrefresh = (ACPI_PM_TIMER_HZ + period / 2u) / period;
    struct text_stream name = {.buffer = display->mode.name, .capacity = sizeof(mode.name) - 1};
    text_unsigned(&name, width);
    text_string(&name, "x");
    text_unsigned(&name, height);
    return 0;
}

int hd520_display_probe(struct hd520_device *device, const struct framebuffer *fb,
                         uint64_t physical)
{
    struct hd520_display *display = &device->display;
    if (!fb->available || fb->backend != FRAMEBUFFER_BACKEND_BOOT ||
        fb->type != MULTIBOOT2_FRAMEBUFFER_TYPE_RGB || fb->bpp != 32 ||
        fb->bytes_per_pixel != 4 || fb->red_field_position != 16 ||
        fb->green_field_position != 8 || fb->blue_field_position != 0 ||
        fb->red_mask_size != 8 || fb->green_mask_size != 8 || fb->blue_mask_size != 8 ||
        fb->width < 8 || fb->width > 8176 || fb->height < 8 || fb->height > 4096 ||
        fb->pitch < fb->width * 4 || fb->pitch > 32767 || (fb->pitch & 63) ||
        physical < device->gmadr)
        return -EOPNOTSUPP;

    uint64_t address = physical - device->gmadr;
    uint32_t bytes = fb->pitch * fb->height;
    /* Match the active GGTT address inside the low firmware aperture. Only
     * the already-mapped firmware framebuffer is used on the CPU side. */
    if ((address & (HD520_PAGE - 1)) || bytes > HD520_MAX_FRAME ||
        address >= 128u * HD520_MIB || bytes > 128u * HD520_MIB - address)
        return -EOPNOTSUPP;
    uint32_t first = address / HD520_PAGE;
    uint32_t pages = (bytes + HD520_PAGE - 1) / HD520_PAGE;
    if (first + pages > device->ggtt_bytes / sizeof(uint64_t))
        return -EOPNOTSUPP;

    display->power = hd520_read(device, POWER_WELLS) & (POWER_WELL_1 | POWER_WELL_2);
    if (!powered(device, display->power))
        return -EOPNOTSUPP;
    display->plane = hd520_read(device, PLANE_CONTROL);
    display->ddi = hd520_read(device, EDP_DDI);
    uint32_t input_pipe = (display->ddi >> 12) & 7;
    /* XRGB8888, linear, no rotation, keying, compression or channel swap. */
    const uint32_t incompatible = (3u << 21) | (1u << 20) | (1u << 15) |
                                  (7u << 10) | (3u << 8) | (3u << 6) | (3u << 4) | 3u;
    if (!(display->plane & DISPLAY_ENABLE) || (display->plane & incompatible) ||
        ((display->plane >> 24) & 15) != 4 || !(display->ddi & DISPLAY_ENABLE) ||
        ((display->ddi >> 24) & 7) != 2 ||
        (input_pipe != 0 && input_pipe != 4) ||
        (hd520_read(device, PLANE_LIVE) & HD520_SURFACE_MASK) != address)
        return -EOPNOTSUPP;

    display->pitch = fb->pitch;
    display->bytes = bytes;
    display->latched_address = display->firmware_address = (uint32_t)address;
    int ret = read_mode(device, fb->width, fb->height, (uint32_t)address);
    if (ret)
        return ret;
    display->firmware_entries = kernel_malloc((size_t)pages * sizeof(uint64_t));
    if (!display->firmware_entries)
        return -ENOMEM;
    display->firmware_pages = pages;
    for (uint32_t i = 0; i < pages; ++i) {
        uint64_t entry = device->ggtt[first + i];
        if (!(entry & 1) || entry == UINT64_MAX)
            return -EOPNOTSUPP;
        display->firmware_entries[i] = entry;
    }
    return hd520_display_validate(device);
}

/** @brief Confirm the pipe, firmware mappings and scanout ownership. */
static int validate_static(const struct hd520_device *device)
{
    const struct hd520_display *display = &device->display;
    if (!display->firmware_entries || !hd520_accessible(device) || !plane_matches(device))
        return -EIO;
    uint32_t first = display->firmware_address / HD520_PAGE;
    for (uint32_t i = 0; i < display->firmware_pages; ++i)
        if (device->ggtt[first + i] != display->firmware_entries[i])
            return -EIO;
    return 0;
}

int hd520_display_validate(const struct hd520_device *device)
{
    int ret = validate_static(device);
    if (ret)
        return ret;
    return !device->display.flip_pending &&
           (hd520_read(device, PLANE_LIVE) & HD520_SURFACE_MASK) ==
               device->display.latched_address ? 0 : -EIO;
}

/** @brief Arm a surface without blocking the execution owner until vblank. */
static void queue_flip(struct hd520_device *device, uint32_t address)
{
    struct hd520_display *display = &device->display;
    display->target_address = address;
    display->flip_pending = true;
    hd520_write(device, PLANE_SURFACE, address);
    /* Read the frame after posting the write. A restore can supersede an
     * uncertain flip while the old firmware address is still live. */
    display->previous_frame = hd520_read(device, FRAME_COUNT);
    display->deadline = hd520_deadline(HD520_TIMEOUT_US);
}

int hd520_display_flip(struct hd520_device *device, uint32_t address)
{
    int ret = hd520_display_validate(device);
    if (ret)
        return ret;
    queue_flip(device, address);
    return 0;
}

int hd520_display_poll(struct hd520_device *device)
{
    struct hd520_display *display = &device->display;
    if (!display->flip_pending)
        return 0;
    uint32_t frame;
    int ret = sample_frame(device, display->target_address, display->previous_frame, &frame);
    if (ret == -EAGAIN)
        return hd520_poll(&display->deadline) ? -EAGAIN : -ETIMEDOUT;
    if (!ret)
        ret = validate_static(device);
    if (ret)
        return ret;
    display->latched_frame = frame;
    display->latched_address = display->target_address;
    display->flip_pending = false;
    return 0;
}

int hd520_display_restore(struct hd520_device *device)
{
    struct hd520_display *display = &device->display;
    if (!display->flip_pending && display->latched_address == display->firmware_address)
        return 0;
    int ret = validate_static(device);
    if (ret)
        return ret;
    queue_flip(device, display->firmware_address);
    do {
        ret = hd520_display_poll(device);
    } while (ret == -EAGAIN);
    if (!ret)
        device->front = -1;
    return ret;
}

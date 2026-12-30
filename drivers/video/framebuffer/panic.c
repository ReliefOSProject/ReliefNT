/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/framebuffer.h>
#include <linux/kmsg_dump.h>

/* The fatal console alone writes these bounds after the other CPUs stop. */
static struct { uint32_t left, right; } lines[8192];
static bool full_screen;

void framebuffer_panic_prepare(void)
{
    full_screen = false;
    for (unsigned int i = 0; i < sizeof(lines) / sizeof(*lines); ++i) {
        lines[i].left = UINT32_MAX;
        lines[i].right = 0;
    }
}

/** @brief Track only painted spans to preserve the rest of a graphical VT. */
void framebuffer_panic_damage(uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
    const struct framebuffer *fb = framebuffer_get();
    if (x >= fb->width || y >= fb->height) return;
    if (width > fb->width - x) width = fb->width - x;
    if (height > fb->height - y) height = fb->height - y;
    if (!x && !y && width == fb->width && height == fb->height) {
        full_screen = true;
        return;
    }
    for (uint32_t i = y; i < y + height && i < sizeof(lines) / sizeof(*lines); ++i) {
        if (lines[i].left > x) lines[i].left = x;
        if (lines[i].right < x + width) lines[i].right = x + width;
    }
}

bool framebuffer_panic_span(uint32_t y, uint32_t *left, uint32_t *right)
{
    const struct framebuffer *fb = framebuffer_get();
    if (y >= fb->height || !fb->available) return false;
    if (full_screen) {
        *left = 0;
        *right = fb->width;
        return true;
    }
    if (y >= sizeof(lines) / sizeof(*lines) || lines[y].left >= lines[y].right) return false;
    *left = lines[y].left;
    *right = lines[y].right;
    return true;
}

void framebuffer_panic_present(void)
{
    kmsg_dump(KMSG_DUMP_PANIC);
    framebuffer_panic_prepare();
}

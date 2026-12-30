#include "internal.h"
#include <reliefnt/export.h>

static void framebuffer_write_native(uint32_t x, uint32_t y, uint32_t color);

static uint32_t framebuffer_read_native(uint32_t x, uint32_t y);

static void framebuffer_char(uint32_t x, uint32_t y, char ch, uint32_t fg, uint32_t bg);

static void framebuffer_char_transparent(uint32_t x, uint32_t y, char ch, uint32_t fg);


uint8_t *framebuffer_pixel_ptr(uint32_t x, uint32_t y)
{
    return (uint8_t *)fb.pixels + (uint64_t)y * fb.pitch +
           (uint64_t)x * fb.bytes_per_pixel;
}

/** @brief Store one already converted pixel using its exact device width.
 * @param pixel Valid mapped pixel. @param bytes Pixel size from one to four.
 * @param color Native pixel value.
 * Caller retains display exclusion. An aligned 32-bit format uses one device
 * store; other formats preserve exact byte writes without padding accesses.
 */
static inline void framebuffer_store_native(uint8_t *pixel, uint8_t bytes, uint32_t color)
{
    if (bytes == 4u && !((uintptr_t)pixel & 3u)) {
        *(volatile uint32_t *)pixel = color;
        return;
    }
    for (uint8_t byte = 0; byte < bytes; ++byte) {
        pixel[byte] = (uint8_t)(color >> (byte * 8u));
    }
}

/** @brief Store one native pixel in the active framebuffer. */
static void framebuffer_write_native(uint32_t x, uint32_t y, uint32_t color)
{
    framebuffer_store_native(framebuffer_pixel_ptr(x, y), fb.bytes_per_pixel, color);
}

/**
 * @brief Expand complete glyph rows into pairs of aligned native pixels.
 * @param pixel Aligned start of the glyph; each scanline has the same alignment.
 * @param pitch Bytes between scanlines. @param height Number of visible rows.
 * @param bits Glyph scanlines. @param columns Number of eight-pixel columns.
 * @param fg Native foreground. @param bg Native background.
 */
static void framebuffer_draw_glyph32(uint8_t *pixel, uint32_t pitch, uint32_t height,
                                     const uint8_t *bits, unsigned columns,
                                     uint64_t fg, uint64_t bg)
{
    const uint64_t pair[] = {
        bg | (bg << 32), bg | (fg << 32), fg | (bg << 32), fg | (fg << 32),
    };
    for (uint32_t row = 0; row < height; ++row) {
        volatile uint64_t *dst = (volatile uint64_t *)(pixel + (uint64_t)row * pitch);
        for (unsigned col = 0; col < columns; ++col, dst += 4) {
            uint8_t mask = *bits++;
            dst[0] = pair[mask >> 6];
            dst[1] = pair[(mask >> 4) & 3u];
            dst[2] = pair[(mask >> 2) & 3u];
            dst[3] = pair[mask & 3u];
        }
    }
}

/** @brief Convert both colors once and paint only visible glyph rows. */
void framebuffer_draw_glyph_to(const struct framebuffer *target, uint32_t x, uint32_t y,
                               const uint8_t *bits, unsigned columns,
                               uint32_t fg, uint32_t bg)
{
    if (!target || !target->available || !target->pixels ||
        !target->bytes_per_pixel || target->bytes_per_pixel > 4u ||
        x >= target->width || y >= target->height ||
        target->pitch < (uint64_t)target->width * target->bytes_per_pixel)
        return;

    uint32_t width = columns * RELIEFOS_FONT_W;
    uint32_t height = RELIEFOS_FONT_H;
    if (width > target->width - x) width = target->width - x;
    if (height > target->height - y) height = target->height - y;
    fg = framebuffer_native_color_for(target, fg);
    bg = framebuffer_native_color_for(target, bg);

    uint8_t bytes = target->bytes_per_pixel;
    uint8_t *start = (uint8_t *)target->pixels + (uint64_t)y * target->pitch + (uint64_t)x * bytes;
    if (bytes == 4u && width == columns * RELIEFOS_FONT_W &&
        !(((uintptr_t)start | target->pitch) & 7u)) {
        framebuffer_draw_glyph32(start, target->pitch, height, bits, columns, fg, bg);
        return;
    }
    for (uint32_t row = 0; row < height; ++row) {
        uint8_t *pixel = start + (uint64_t)row * target->pitch;
        const uint8_t *glyph_row = bits + row * columns;
        for (uint32_t col = 0; col < width; ++col, pixel += bytes) {
            uint32_t color = glyph_row[col / 8u] & (0x80u >> (col % 8u)) ? fg : bg;
            framebuffer_store_native(pixel, bytes, color);
        }
    }
}

static uint32_t framebuffer_read_native(uint32_t x, uint32_t y)
{
    const uint8_t *pixel = framebuffer_pixel_ptr(x, y);
    uint32_t color = 0;
    for (uint8_t byte = 0; byte < fb.bytes_per_pixel; ++byte) {
        color |= (uint32_t)pixel[byte] << (byte * 8u);
    }
    return color;
}

void framebuffer_clear(uint32_t color)
{
    framebuffer_rect_to(&fb, 0, 0, fb.width, fb.height, color);
}

void framebuffer_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color)
{
    framebuffer_rect_to(&fb, x, y, w, h, color);
}

/** @brief Fill aligned native pixels without touching caller SIMD state.
 * @param dst Start of a writable 32-bit pixel span. @param count Pixel count.
 * @param color Already converted native color.
 */
static void framebuffer_fill32(uint8_t *dst, size_t count, uint32_t color)
{
    __asm__ volatile("cld; rep stosl" : "+D"(dst), "+c"(count) : "a"(color) : "memory", "cc");
}

/**
 * @brief Fill an axis-aligned rectangle in an explicit framebuffer target.
 * @param target Framebuffer whose pixel storage receives the fill.
 * @param x Left pixel coordinate.
 * @param y Top pixel coordinate.
 * @param w Rectangle width in pixels.
 * @param h Rectangle height in pixels.
 * @param color Logical RGB color to fill.
 */
void framebuffer_rect_to(const struct framebuffer *target,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                         uint32_t color)
{
    uint64_t minimum_pitch;
    uint32_t native_color;
    if (!target || !target->available || !target->pixels || !target->width ||
        !target->height || !target->bytes_per_pixel ||
        target->bytes_per_pixel > 4u || x >= target->width || y >= target->height) {
        return;
    }
    minimum_pitch = (uint64_t)target->width * target->bytes_per_pixel;
    if (target->pitch < minimum_pitch) {
        return;
    }
    if (w > target->width - x) {
        w = target->width - x;
    }
    if (h > target->height - y) {
        h = target->height - y;
    }
    native_color = framebuffer_native_color_for(target, color);
    uint8_t bytes = target->bytes_per_pixel;
    size_t row_bytes = (size_t)w * bytes;
    uint8_t *start = (uint8_t *)target->pixels + (uint64_t)y * target->pitch + (uint64_t)x * bytes;
    bool aligned32 = bytes == 4u && !(((uintptr_t)start | target->pitch) & 3u);
    uint8_t low = (uint8_t)native_color;
    bool repeated24 = bytes == 3u && (native_color & 0x00ffffffu) == low * 0x010101u;
    if (row_bytes == target->pitch) {
        if (aligned32) {
            framebuffer_fill32(start, (size_t)w * h, native_color);
            return;
        }
        if (repeated24) {
            __builtin_memset(start, low, row_bytes * h);
            return;
        }
    }
    for (uint32_t row = 0; row < h; ++row) {
        uint8_t *pixel = start + (uint64_t)row * target->pitch;
        if (aligned32) framebuffer_fill32(pixel, w, native_color);
        else if (repeated24) __builtin_memset(pixel, low, row_bytes);
        else for (uint32_t col = 0; col < w; ++col, pixel += bytes)
            framebuffer_store_native(pixel, bytes, native_color);
    }
}

void framebuffer_blit(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t stride, const uint32_t *pixels)
{
    if (!fb.available || !pixels || x >= fb.width || y >= fb.height || stride < w) {
        return;
    }
    if (x + w > fb.width) {
        w = fb.width - x;
    }
    if (y + h > fb.height) {
        h = fb.height - y;
    }
    for (uint32_t yy = 0; yy < h; ++yy) {
        const uint32_t *src = pixels + (uint64_t)yy * stride;
        for (uint32_t xx = 0; xx < w; ++xx) {
            framebuffer_write_native(x + xx, y + yy,
                                     framebuffer_native_color(src[xx]));
        }
    }
}

uint32_t framebuffer_get_pixel(uint32_t x, uint32_t y)
{
    if (!fb.available || x >= fb.width || y >= fb.height) {
        return 0;
    }
    return framebuffer_logical_color(framebuffer_read_native(x, y));
}

void framebuffer_put_pixel(uint32_t x, uint32_t y, uint32_t color)
{
    if (!fb.available || x >= fb.width || y >= fb.height) {
        return;
    }
    framebuffer_write_native(x, y, framebuffer_native_color(color));
}

/** @brief Read one boot-console pixel as logical RGB without locks or allocation.
 * @param x Column. @param y Row. @return RGB or zero outside the available frame.
 * Caller serializes drawing; fatal owners may use it after stopping peer CPUs.
 */
uint32_t framebuffer_get_pixel_public(uint32_t x, uint32_t y)
{
    return framebuffer_get_pixel(x, y);
}
EXPORT_SYMBOL(framebuffer_get_pixel_public);

void framebuffer_put_pixel_public(uint32_t x, uint32_t y, uint32_t color)
{
    framebuffer_put_pixel(x, y, color);
}

static void framebuffer_char(uint32_t x, uint32_t y, char ch, uint32_t fg, uint32_t bg)
{
    const uint8_t *glyph = reliefos_psf_glyph(ch);
    for (uint32_t row = 0; row < RELIEFOS_FONT_H; ++row) {
        for (uint32_t col = 0; col < RELIEFOS_FONT_W; ++col) {
            uint32_t color = (glyph[row] & (uint8_t)(0x80u >> col)) ? fg : bg;
            framebuffer_rect(x + col, y + row, 1, 1, color);
        }
    }
}

static void framebuffer_char_transparent(uint32_t x, uint32_t y, char ch, uint32_t fg)
{
    const uint8_t *glyph = reliefos_psf_glyph(ch);
    for (uint32_t row = 0; row < RELIEFOS_FONT_H; ++row) {
        for (uint32_t col = 0; col < RELIEFOS_FONT_W; ++col) {
            if (glyph[row] & (uint8_t)(0x80u >> col)) {
                framebuffer_rect(x + col, y + row, 1, 1, fg);
            }
        }
    }
}

void framebuffer_text(uint32_t x, uint32_t y, const char *text, uint32_t fg, uint32_t bg)
{
    for (uint32_t i = 0; text && text[i]; ++i) {
        framebuffer_char(x + i * RELIEFOS_FONT_W, y, text[i], fg, bg);
    }
}

void framebuffer_text_transparent(uint32_t x, uint32_t y, const char *text, uint32_t fg)
{
    for (uint32_t i = 0; text && text[i]; ++i) {
        framebuffer_char_transparent(x + i * RELIEFOS_FONT_W, y, text[i], fg);
    }
}

#define VGA_WIDTH 80
#define VGA_HEIGHT 25

#include <reliefnt/console.h>
#include <reliefnt/mm.h>
#include <reliefnt/paging.h>

static volatile uint16_t *vga;
static uint8_t row;
static uint8_t col;
static uint8_t color = 0x1f;

static uint16_t entry(char ch)
{
    return (uint16_t)ch | ((uint16_t)color << 8);
}

static void scroll(void)
{
    for (uint32_t y = 1; y < VGA_HEIGHT; ++y) {
        for (uint32_t x = 0; x < VGA_WIDTH; ++x) {
            vga[(y - 1) * VGA_WIDTH + x] = vga[y * VGA_WIDTH + x];
        }
    }
    for (uint32_t x = 0; x < VGA_WIDTH; ++x) {
        vga[(VGA_HEIGHT - 1) * VGA_WIDTH + x] = entry(' ');
    }
    row = VGA_HEIGHT - 1;
}

/** @copydoc vga_init */
bool vga_init(void)
{
    const uint64_t text_memory = 0xb8000;
    if (!paging_mmio_uncached(text_memory, VGA_WIDTH * VGA_HEIGHT * sizeof(*vga)))
        return false;
    vga = mm_phys_to_virt(text_memory);
    if (!vga) return false;
    row = 0;
    col = 0;
    for (uint32_t y = 0; y < VGA_HEIGHT; ++y) {
        for (uint32_t x = 0; x < VGA_WIDTH; ++x) {
            vga[y * VGA_WIDTH + x] = entry(' ');
        }
    }
    return true;
}

void vga_putc(char ch)
{
    if (!vga) {
        return;
    }
    if (ch == '\r') {
        return;
    }
    if (ch == '\n') {
        col = 0;
        if (++row == VGA_HEIGHT) {
            scroll();
        }
        return;
    }
    vga[row * VGA_WIDTH + col] = entry(ch);
    if (++col == VGA_WIDTH) {
        col = 0;
        if (++row == VGA_HEIGHT) {
            scroll();
        }
    }
}

void vga_write_at(uint8_t x, uint8_t y, const char *s)
{
    if (!vga || x >= VGA_WIDTH || y >= VGA_HEIGHT) {
        return;
    }
    uint32_t pos = y * VGA_WIDTH + x;
    for (uint32_t i = 0; s && s[i] && x + i < VGA_WIDTH; ++i) {
        vga[pos + i] = entry(s[i]);
    }
}

/** @brief Keep the text cursor where possible and select bright text on black. */
void vga_panic_begin(void)
{
    color = 0x0f;
    if (row >= VGA_HEIGHT || col >= VGA_WIDTH) row = col = 0;
}

/**
 * @brief Output a literal ASCII character with no background attribute bits.
 * @param ch Character to render.
 * @param foreground VGA foreground color index.
 */
void vga_panic_putc(char ch, uint8_t foreground)
{
    color = foreground & 0x0f;
    if (ch == '\r') { col = 0; return; }
    vga_putc(ch);
}

/* SPDX-License-Identifier: Apache-2.0 */
/* Hardware text mode is confined to a legacy text handoff. */
#include <reliefnt/vga_text.h>
#include <reliefnt/framebuffer.h>
#include <reliefnt/mm.h>
#include <reliefnt/paging.h>
#include <linux/io.h>
#include <linux/errno.h>
#include <reliefos/psf_font.h>

static volatile uint16_t *text_memory;
static volatile uint8_t *font_memory;
static bool ready, text_active, transitioning;
static uint16_t text_shadow[2000];
static bool text_shadow_valid;
static uint8_t cursor_shape;
static unsigned cursor_position;
static uint8_t saved_misc, saved_seq[5], saved_crtc[25], saved_gr[9], saved_ac[21], saved_dac[768];

/** @brief Read one indexed byte register while the caller owns device I/O. */
static uint8_t reg_read(uint16_t port, uint8_t index)
{ outb(index,port); return inb(port+1); }
/** @brief Write one indexed byte register while the caller owns device I/O. */
static void reg_write(uint16_t port, uint8_t index, uint8_t value)
{ outb(index,port); outb(value,port+1); }
/** @brief Reset the attribute flip-flop before selecting its index. */
static void ac_write(uint8_t index, uint8_t value)
{ (void)inb(0x3da); outb(index,0x3c0); outb(value,0x3c0); }
/** @brief Restore video-enable after attribute-register accesses. */
static void unblank(void)
{ (void)inb(0x3da); outb(0x20,0x3c0); }
/** @brief Capture VGA registers/DAC before a destructive legacy mode switch. */
static void save_vga(void)
{
    saved_misc = inb(0x3cc);
    for (unsigned i=0;i<5;++i) saved_seq[i]=reg_read(0x3c4,i);
    for (unsigned i=0;i<25;++i) saved_crtc[i]=reg_read(0x3d4,i);
    for (unsigned i=0;i<9;++i) saved_gr[i]=reg_read(0x3ce,i);
    for (unsigned i=0;i<21;++i) {
        (void)inb(0x3da); outb(i,0x3c0); saved_ac[i]=inb(0x3c1);
    }
    outb(0,0x3c7);
    for (unsigned i=0;i<768;++i) saved_dac[i]=inb(0x3c9);
    unblank();
}

/** @brief Program VGA mode 3 timing, font planes and a fixed 16-color palette. */
static void program_text(void)
{
    text_shadow_valid = false;
    static const uint8_t seq[5]={3,0,3,0,2};
    static const uint8_t crtc[25]={
        0x5f,0x4f,0x50,0x82,0x55,0x81,0xbf,0x1f,0,0x4f,0x0d,0x0e,0,0,0,0x50,
        0x9c,0x0e,0x8f,0x28,0x1f,0x96,0xb9,0xa3,0xff};
    static const uint8_t gr[9]={0,0,0,0,0,0x10,0x0e,0,0xff};
    outb(0x67,0x3c2);
    for (unsigned i=0;i<5;++i) reg_write(0x3c4,i,seq[i]);
    reg_write(0x3d4,0x11,reg_read(0x3d4,0x11)&0x7f);
    for (unsigned i=0;i<25;++i) reg_write(0x3d4,i,crtc[i]);
    /* Font stores use the VGA raster pipeline too. EFI need not leave its
     * write mode, set/reset, rotation or bit mask in a useful text state. */
    for (unsigned i=0;i<9;++i) reg_write(0x3ce,i,gr[i]);
    /* Plane 2 is the glyph RAM: 32 bytes per glyph, 16 visible scanlines. */
    reg_write(0x3c4,2,4); reg_write(0x3c4,4,6);
    reg_write(0x3ce,4,2); reg_write(0x3ce,5,0); reg_write(0x3ce,6,0);
    for (unsigned glyph=0;glyph<256;++glyph)
        for (unsigned line=0;line<32;++line)
            font_memory[glyph*32+line]=line<16 ? reliefos_lat15_vga16_psf[4+glyph*16+line] : 0;
    for (unsigned i=0;i<5;++i) reg_write(0x3c4,i,seq[i]);
    for (unsigned i=0;i<9;++i) reg_write(0x3ce,i,gr[i]);
    for (unsigned i=0;i<16;++i) ac_write(i,i);
    ac_write(16,4); ac_write(17,0); ac_write(18,15); ac_write(19,8); ac_write(20,0);
    /* Six-bit DAC intensity: bit 3 brightens each component, no blink bit. */
    outb(0xff,0x3c6); outb(0,0x3c8);
    for (unsigned i=0;i<16;++i) {
        unsigned bright=(i&8)?21:0;
        unsigned r=((i&4)?42:0)+bright, g=((i&2)?42:0)+bright, b=((i&1)?42:0)+bright;
        if (i==6) g=21;
        outb(r,0x3c9); outb(g,0x3c9); outb(b,0x3c9);
    }
    unblank();
}

/** @brief Restore legacy registers, leaving extended graphics enable until last. */
static void restore_vga(void)
{
    outb(saved_misc,0x3c2);
    for(unsigned i=0;i<5;++i) reg_write(0x3c4,i,saved_seq[i]);
    reg_write(0x3d4,0x11,reg_read(0x3d4,0x11)&0x7f);
    for(unsigned i=0;i<25;++i) reg_write(0x3d4,i,saved_crtc[i]);
    for(unsigned i=0;i<9;++i) reg_write(0x3ce,i,saved_gr[i]);
    for(unsigned i=0;i<21;++i) ac_write(i,saved_ac[i]);
    outb(0,0x3c8);
    for(unsigned i=0;i<768;++i) outb(saved_dac[i],0x3c9);
    unblank();
}

/** @brief Enter text mode only after the active graphics provider is quiescent. */
int vga_text_hw_enter(void)
{
    if (!ready) return -ENODEV;
    if (text_active) return 0;
    save_vga();
    program_text(); text_active=true;
    return 0;
}

/** @brief Return to the saved pixel mode before the VT exposes GUI scanout. */
int vga_text_hw_leave(void)
{
    if (!ready) return -ENODEV;
    if (!text_active) return 0;
    transitioning=true;
    restore_vga();
    text_active=false;
    transitioning=false;
    return 0;
}

/** @brief Bind only known VGA-compatible display devices or a legacy text handoff. */
int vga_text_hw_init(bool legacy_boot)
{
    if (!legacy_boot || framebuffer_get()->available) return -ENODEV;
    if (!paging_mmio_uncached(0xa0000,0x20000)) return -EIO;
    font_memory=mm_phys_to_virt(0xa0000); text_memory=mm_phys_to_virt(0xb8000);
    if (!font_memory || !text_memory || inb(0x3cc)==0xff) return -ENODEV;
    ready=true;
    return vga_text_hw_enter();
}

/** @brief Publish updated cells and cursor registers to the text-owned aperture. */
void vga_text_hw_present(const uint16_t *cells, unsigned x, unsigned y,
                         bool visible, unsigned style, bool reverse)
{
    if (!ready || !text_active || transitioning || !cells) return;
    for (unsigned i = 0; i < sizeof(text_shadow) / sizeof(text_shadow[0]); ++i) {
        uint16_t value = cells[i];
        if (reverse) value = (value & 255) | ((value & 0x0f00) << 4) | ((value & 0xf000) >> 4);
        if (!text_shadow_valid || text_shadow[i] != value) {
            text_memory[i] = value;
            text_shadow[i] = value;
        }
    }
    bool block = style == 1 || style == 2;
    uint8_t shape = visible ? (block ? 0 : 14) : 0x20;
    if (!text_shadow_valid || shape != cursor_shape) {
        reg_write(0x3d4, 10, shape);
        cursor_shape = shape;
    }
    if (!text_shadow_valid) reg_write(0x3d4, 11, 15);
    unsigned position = y < 25 && x < 80 ? y * 80 + x : 0;
    if (!text_shadow_valid || position != cursor_position) {
        reg_write(0x3d4, 14, (uint8_t)(position >> 8));
        reg_write(0x3d4, 15, (uint8_t)position);
        cursor_position = position;
    }
    text_shadow_valid = true;
}

/** @brief Force the emergency text scanout with no device-lock dependency. */
void vga_text_hw_panic(void)
{
    if (!ready) return;
    program_text(); transitioning=false; text_active=true;
}

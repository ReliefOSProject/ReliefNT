/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/vga_text.h>
#include <reliefnt/framebuffer.h>
#include <reliefnt/mm.h>
#include <reliefnt/paging.h>
#include <asm/pci_x86.h>
#include <linux/export.h>
#include <linux/io.h>
#include <linux/errno.h>
#include <reliefos/psf_font.h>

#define BOCHS_DISPI_INDEX 0x1ce
#define BOCHS_DISPI_DATA 0x1cf
#define BOCHS_DISPI_ID 0
#define BOCHS_DISPI_ENABLE 4
#define BOCHS_DISPI_VIRT_WIDTH 6
#define BOCHS_DISPI_X_OFFSET 8
#define BOCHS_DISPI_Y_OFFSET 9
#define BOCHS_DISPI_MEMORY 10
#define BOCHS_DISPI_ENABLED 0x01
#define BOCHS_DISPI_NOCLEAR 0x80

DEFINE_SPINLOCK(vga_scanout_lock);
EXPORT_SYMBOL(vga_scanout_lock);

static volatile uint16_t *text_memory;
static volatile uint8_t *font_memory;
static bool ready, text_active, bochs_compatible;
static unsigned int bochs_bus, bochs_devfn;
static bool graphics_blank;
static uint16_t saved_dispi_enable;
static uint16_t text_shadow[2000];
static bool text_shadow_valid;
static uint8_t cursor_shape;
static unsigned cursor_position;
static uint8_t saved_misc, saved_seq[5], saved_crtc[25], saved_gr[9], saved_ac[21], saved_dac[768];
static void present_cells(const uint16_t *cells, unsigned x, unsigned y,
                          bool visible, unsigned style, bool reverse);

static uint16_t dispi_read(unsigned int index)
{
    outw(index, BOCHS_DISPI_INDEX);
    return inw(BOCHS_DISPI_DATA);
}

static void dispi_write(unsigned int index, uint16_t value)
{
    outw(index, BOCHS_DISPI_INDEX);
    outw(value, BOCHS_DISPI_DATA);
}

/** @brief Match the boot surface to a VGA-compatible Bochs PCI aperture. */
static bool bochs_boot_scanout(const struct framebuffer *fb)
{
    for (unsigned int bus = 0; bus < 256; ++bus) {
        for (unsigned int slot = 0; slot < 32; ++slot) {
            unsigned int devfn = PCI_DEVFN(slot, 0);
            u32 id, class, bar;
            if (raw_pci_read(0, bus, devfn, PCI_VENDOR_ID, 4, &id) || id != 0x11111234u ||
                raw_pci_read(0, bus, devfn, PCI_CLASS_REVISION, 4, &class) ||
                class >> 16 != PCI_CLASS_DISPLAY_VGA ||
                raw_pci_read(0, bus, devfn, PCI_BASE_ADDRESS_0, 4, &bar) ||
                (bar & PCI_BASE_ADDRESS_SPACE)) continue;
            u64 base = bar & PCI_BASE_ADDRESS_MEM_MASK;
            if (!base || fb->reservation_start < base) continue;
            uint16_t vbe_id = dispi_read(BOCHS_DISPI_ID);
            if (vbe_id < 0xb0c0 || vbe_id > 0xb0c5) return false;
            u64 size = (u64)dispi_read(BOCHS_DISPI_MEMORY) << 16;
            u64 offset = fb->reservation_start - base;
            if (offset < size && fb->reservation_bytes <= size - offset) {
                bochs_bus = bus;
                bochs_devfn = devfn;
                return true;
            }
        }
    }
    return false;
}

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
    unsigned long flags;
    spin_lock_irqsave(&vga_scanout_lock, flags);
    if (!text_active) {
        save_vga();
        if (bochs_compatible) {
            saved_dispi_enable = dispi_read(BOCHS_DISPI_ENABLE);
            dispi_write(BOCHS_DISPI_ENABLE, 0);
        }
        program_text();
        text_active = true;
    }
    spin_unlock_irqrestore(&vga_scanout_lock, flags);
    return 0;
}

/** @copydoc vga_text_reclaim_bochs */
void vga_text_reclaim_bochs(unsigned int domain, unsigned int bus, unsigned int devfn, bool blank)
{
    if (!bochs_compatible || domain || bus != bochs_bus || devfn != bochs_devfn) return;
    graphics_blank = blank;
    if (!text_active) return;
    uint16_t enable = dispi_read(BOCHS_DISPI_ENABLE);
    if (enable & BOCHS_DISPI_ENABLED) {
        bool repaint = text_shadow_valid;
        saved_dispi_enable = enable;
        dispi_write(BOCHS_DISPI_ENABLE, 0);
        program_text();
        if (repaint)
            present_cells(text_shadow, cursor_position % 80, cursor_position / 80,
                          cursor_shape != 0x20, cursor_shape == 0, false);
    }
    unblank();
}
EXPORT_SYMBOL(vga_text_reclaim_bochs);

/** @brief Return to the saved pixel mode before the VT exposes GUI scanout. */
int vga_text_hw_leave(void)
{
    if (!ready) return -ENODEV;
    unsigned long flags;
    int rc = 0;
    spin_lock_irqsave(&vga_scanout_lock, flags);
    if (text_active) {
        restore_vga();
        if (bochs_compatible && (saved_dispi_enable & BOCHS_DISPI_ENABLED)) {
            uint16_t width = dispi_read(BOCHS_DISPI_VIRT_WIDTH);
            uint16_t x = dispi_read(BOCHS_DISPI_X_OFFSET);
            uint16_t y = dispi_read(BOCHS_DISPI_Y_OFFSET);
            /* Enabling resets offsets. Keep the most recent KMS scanout and VRAM. */
            dispi_write(BOCHS_DISPI_ENABLE, saved_dispi_enable | BOCHS_DISPI_NOCLEAR);
            if (!(dispi_read(BOCHS_DISPI_ENABLE) & BOCHS_DISPI_ENABLED)) {
                program_text();
                rc = -EIO;
            } else {
                dispi_write(BOCHS_DISPI_VIRT_WIDTH, width);
                dispi_write(BOCHS_DISPI_X_OFFSET, x);
                dispi_write(BOCHS_DISPI_Y_OFFSET, y);
            }
        }
        if (!rc && bochs_compatible && graphics_blank) {
            (void)inb(0x3da);
            outb(0, 0x3c0);
        }
        if (!rc) text_active = false;
    }
    spin_unlock_irqrestore(&vga_scanout_lock, flags);
    return rc;
}

/** @brief Bind only known VGA-compatible display devices or a legacy text handoff. */
int vga_text_hw_init(bool legacy_boot)
{
    const struct framebuffer *fb = framebuffer_get();
    if (fb->available) {
        bochs_compatible = bochs_boot_scanout(fb);
        if (!bochs_compatible) return -ENODEV;
    } else if (!legacy_boot) return -ENODEV;
    if (!paging_mmio_uncached(0xa0000,0x20000)) return -EIO;
    font_memory=mm_phys_to_virt(0xa0000); text_memory=mm_phys_to_virt(0xb8000);
    if (!font_memory || !text_memory || inb(0x3cc)==0xff) return -ENODEV;
    ready=true;
    return vga_text_hw_enter();
}

/** @brief Publish cells with exclusive ownership of the text aperture. */
static void present_cells(const uint16_t *cells, unsigned x, unsigned y,
                          bool visible, unsigned style, bool reverse)
{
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

/** @copydoc vga_text_hw_present */
void vga_text_hw_present(const uint16_t *cells, unsigned x, unsigned y,
                         bool visible, unsigned style, bool reverse)
{
    if (!ready || !cells) return;
    unsigned long flags;
    spin_lock_irqsave(&vga_scanout_lock, flags);
    if (text_active) present_cells(cells, x, y, visible, style, reverse);
    spin_unlock_irqrestore(&vga_scanout_lock, flags);
}

/** @brief Force the emergency text scanout with no device-lock dependency. */
void vga_text_hw_panic(void)
{
    if (!ready) return;
    if (bochs_compatible) dispi_write(BOCHS_DISPI_ENABLE, 0);
    program_text();
    text_active = true;
}

/** @copydoc vga_text_hw_panic_present */
void vga_text_hw_panic_present(const uint16_t *cells)
{
    if (ready && cells) present_cells(cells, 0, 0, false, 0, false);
}

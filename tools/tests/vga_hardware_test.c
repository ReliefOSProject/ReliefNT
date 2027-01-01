#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <reliefnt/vga_text.h>
#include <reliefnt/framebuffer.h>
#include <asm/pci_x86.h>

static struct framebuffer fb={.available=true,.width=1024,.height=768,
                             .reservation_start=0xe0000000,.reservation_bytes=1024*768*4};
static uint16_t memory[2002],vbe[16]={0xb0c5,1024,768,32,0x41,0,1024,768,0,0,256};
static uint8_t font[8192],seq[256],crtc[256],gr[256],ac[32];
static unsigned si,ci,gi,ai,vi,writes;
static bool flip, fail_mode;
const struct framebuffer *framebuffer_get(void) { return &fb; }
void *mm_phys_to_virt(uint64_t phys) { return phys==0xa0000 ? (void*)font : phys==0xb8000 ? (void*)(memory+1) : NULL; }
bool paging_mmio_uncached(uint64_t p,uint64_t n) { assert(p==0xa0000 && n==0x20000);return true; }
int raw_pci_read(unsigned int domain, unsigned int bus, unsigned int devfn, int reg, int len, u32 *val)
{
    assert(!domain && len == 4);
    *val = UINT32_MAX;
    if (bus || devfn != PCI_DEVFN(2, 0)) return 0;
    if (reg == PCI_VENDOR_ID) *val = 0x11111234;
    else if (reg == PCI_CLASS_REVISION) *val = PCI_CLASS_DISPLAY_VGA << 16;
    else if (reg == PCI_BASE_ADDRESS_0) *val = 0xe0000008;
    return 0;
}
void outb(uint8_t v,uint16_t p)
{
    ++writes;
    switch(p) {
    case 0x3c4: si=v;break; case 0x3c5: seq[si]=v;break;
    case 0x3d4: ci=v;break; case 0x3d5: crtc[ci]=v;break;
    case 0x3ce: gi=v;break; case 0x3cf:
        if(gi==6 && !v && seq[4]==6)
            assert(!gr[0] && !gr[1] && !gr[3] && gr[8]==0xff);
        gr[gi]=v;break;
    case 0x3c0: if(!flip)ai=v&31;else ac[ai]=v;flip=!flip;break;
    default:break;
    }
}
uint8_t inb(uint16_t p)
{
    switch(p) {
    case 0x3cc:return 0x67; case 0x3c5:return seq[si];case 0x3d5:return crtc[ci];
    case 0x3cf:return gr[gi];case 0x3c1:return ac[ai];case 0x3da:flip=false;return 0;
    default:return 0;
    }
}
void outw(uint16_t v,uint16_t p)
{
    ++writes;
    if(p==0x1ce) { vi=v; return; }
    assert(p==0x1cf && vi<16);
    if (vi==4 && (v&1)) {
        if (fail_mode) return;
        assert(v&0x80);
        vbe[6]=vbe[1];
        vbe[8]=vbe[9]=0;
    }
    vbe[vi]=v;
}
uint16_t inw(uint16_t p) { assert(p==0x1cf && vi<16);return vbe[vi]; }
int main(int argc,char **argv)
{
    assert(argc==2);
    if(!strcmp(argv[1],"unsupported")) {
        fb.reservation_start=0xdf000000;
        assert(vga_text_hw_init(false)==-19 && !writes);return 0;
    }
    if (!strcmp(argv[1],"legacy")) {
        fb.available=false;
        assert(vga_text_hw_init(false)==-19 && !writes);
        assert(vga_text_hw_init(true)==0);
        assert(vga_text_hw_leave()==0);
        assert(vbe[4]==0x41);
        return 0;
    }
    /* Firmware is not required to leave the font-write raster state sane. */
    gr[0]=15;gr[1]=15;gr[3]=0x18;gr[8]=0;
    assert(vga_text_hw_init(true)==0);
    /* Disable the firmware-programmed VBE scanout before entering text mode. */
    assert(vbe[4]==0);
    assert(seq[2]==3 && gr[6]==0x0e && crtc[9]==0x4f && !(ac[16]&8));
    uint16_t cells[2000];for(unsigned i=0;i<2000;++i)cells[i]=0x1e41;
    memory[0]=memory[2001]=0xa55a;
    vga_text_hw_present(cells,79,24,true,1,false);
    assert(memory[1]==0x1e41 && memory[2000]==0x1e41 && memory[0]==0xa55a && memory[2001]==0xa55a);
    assert(crtc[14]==7 && crtc[15]==207 && crtc[10]==0);
    unsigned unchanged=writes;
    cells[24]=0x0f42;
    vga_text_hw_present(cells,79,24,true,1,false);
    assert(writes==unchanged && memory[25]==0x0f42 && memory[24]==0x1e41);
    vga_text_hw_present(cells,0,0,false,0,true);
    assert(memory[1]==0xe141 && crtc[10]==0x20);
    assert(vga_text_hw_leave()==0);
    unsigned previous=writes;
    vga_text_hw_present(cells,999,999,true,0,false);
    assert(writes==previous);
    assert(vbe[1]==1024 && vbe[2]==768 && vbe[3]==32 && (vbe[4]&0x41)==0x41);
    memory[25]=0;
    assert(vga_text_hw_enter()==0);
    vga_text_hw_present(cells,0,0,false,0,true);
    assert(memory[25]==0xf042 && crtc[10]==0x20);
    {
        /* KMS sets a new pixel mode while the VT owns the display. */
        vbe[1]=1280;vbe[2]=800;vbe[3]=32;vbe[4]=0x41;
        vbe[6]=1344;vbe[8]=48;vbe[9]=800;
        unsigned long flags;
        spin_lock_irqsave(&vga_scanout_lock, flags);
        vga_text_reclaim_bochs(0, 0, PCI_DEVFN(3, 0), false);
        assert(vbe[4]==0x41);
        vga_text_reclaim_bochs(0, 0, PCI_DEVFN(2, 0), false);
        spin_unlock_irqrestore(&vga_scanout_lock, flags);
        assert(vbe[4]==0);
        assert(vga_text_hw_leave()==0);
        assert(vbe[1]==1280 && vbe[2]==800 && vbe[3]==32);
        assert(vbe[6]==1344 && vbe[8]==48 && vbe[9]==800);
    }
    assert(vga_text_hw_enter()==0);
    fail_mode=true;
    assert(vga_text_hw_leave()==-5 && vbe[4]==0);
    fail_mode=false;
    assert(vga_text_hw_leave()==0);
    /* Emergency mode must also turn off the VBE scanout. */
    vbe[4]=0x41;
    unsigned long flags;
    spin_lock_irqsave(&vga_scanout_lock, flags);
    vga_text_hw_panic();
    vga_text_hw_panic_present(cells);
    spin_unlock_irqrestore(&vga_scanout_lock, flags);
    assert(vbe[4]==0 && seq[2]==3);
    puts("PASS VGA hardware: text register/font setup, 16-color attributes, aperture bounds, cursor and graphic-mode restore");
}

/* These non-PAT fixtures retain the original UC-only aperture. */
bool paging_mmio_writecombined(uint64_t physical,uint64_t bytes)
{ (void)physical;(void)bytes;return false; }

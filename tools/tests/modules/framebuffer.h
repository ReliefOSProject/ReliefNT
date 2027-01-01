/* Test-only white-box composition of the separately built production units. */
#ifndef RELIEFNT_TEST_MODULE_FRAMEBUFFER_H
#define RELIEFNT_TEST_MODULE_FRAMEBUFFER_H
#include "../host-include/asm/irqflags.h"
#include "../../../drivers/video/framebuffer/glyph.c"
#include "../../../drivers/video/framebuffer/present.c"
#include "../../../drivers/video/framebuffer/color.c"
#include "../../../drivers/video/framebuffer/core.c"
#include "../../../drivers/video/framebuffer/panic.c"
#include "../../../drivers/video/framebuffer/draw.c"

/* These fixtures use the CPU framebuffer with no registered fbdev. */
void fbcon_update_screen(void) {}
#endif

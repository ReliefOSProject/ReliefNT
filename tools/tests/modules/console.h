/* Test-only white-box composition of the separately built production units. */
#ifndef RELIEFNT_TEST_MODULE_CONSOLE_H
#define RELIEFNT_TEST_MODULE_CONSOLE_H
#include "../host-include/asm/irqflags.h"
#include <linux/console.h>
#include <linux/vt_kern.h>
#include <linux/workqueue.h>
#include <reliefnt/console.h>
#include <reliefnt/kmsg.h>
#include <reliefnt/vga_text.h>
#include <reliefnt/time.h>

struct workqueue_struct *system_wq;

uint64_t time_ticks(void) { return time_uptime_us() / (1000000u / RELIEFNT_TICK_HZ); }
#ifndef CONSOLE_TEST_SCROLL_WORK
bool queue_delayed_work_on(int cpu, struct workqueue_struct *queue,
                           struct delayed_work *work, unsigned long ticks)
{ (void)cpu; (void)queue; (void)work; (void)ticks; return false; }
#endif
#ifndef VGA_CONSOLE_TEST_HW
int vga_text_hw_init(bool legacy) { (void)legacy; return -19; }
int vga_text_hw_enter(void) { return 0; }
int vga_text_hw_leave(void) { return 0; }
void vga_text_hw_present(const uint16_t *c,unsigned x,unsigned y,bool v,unsigned s,bool r)
{ (void)c;(void)x;(void)y;(void)v;(void)s;(void)r; }
void vga_text_hw_panic(void) {}
void vga_text_hw_panic_present(const uint16_t *cells) { (void)cells; }
#endif
#ifndef CONSOLE_TEST_REPLY
void respond_string(uint32_t number, const char *bytes, size_t length)
{ (void)number; (void)bytes; (void)length; }
#endif

void serial_write(const char *text);
void serial_write_emergency(const char *text, size_t length);

/* These fixtures exercise console rendering and record formatting. Only the
 * standalone UART fixture supplies hardware port behavior. */
static void capture_serial(const char *text, size_t length)
{
    char terminated[KMSG_MESSAGE_MAX + PRINTK_PREFIX_MAX + 32];
    assert(length < sizeof(terminated));
    memcpy(terminated, text, length);
    terminated[length] = 0;
    serial_write(terminated);
}

void printk_console_write(const char *text, size_t length, bool important,
                          unsigned targets)
{
    (void)important;
    if (targets & PRINTK_CONSOLE_SERIAL) capture_serial(text, length);
}

void printk_console_write_emergency(const char *text, size_t length)
{ serial_write_emergency(text, length); }

void call_console_drivers(const char *text, size_t length, bool important)
{
    if (important && oops_in_progress) printk_console_write_emergency(text, length);
    else capture_serial(text, length);
}
#ifndef CONSOLE_TEST_PANIC_SERIAL
void serial_write_emergency(const char *text, size_t length)
{ capture_serial(text, length); }
#endif
int oops_in_progress;
void bust_spinlocks(int entering) { oops_in_progress = entering != 0; }
void console_flush_on_panic(enum con_flush_mode mode) { (void)mode; }

#include "../../../drivers/console/vga_terminal.c"
#include "../../../drivers/console/vga_ansi.c"
#include "../../../drivers/console/vga_console.c"
#include "../../../drivers/video/framebuffer/boot_logo.c"
#include "../../../drivers/console/render.c"
#include "../../../drivers/console/vt.c"
#include "../../../drivers/console/log.c"
#include "kmsg.h"
#include "../../../kernel/printk/printk.c"
#include "../../../drivers/console/ansi.c"
#include "../../../drivers/console/core.c"
#include "../../../drivers/console/panic.c"
#endif

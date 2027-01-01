/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/console.h>
#include "../../console/internal.h"
#include <linux/compiler.h>
#include <linux/init.h>
#include <linux/major.h>
#include <linux/slab.h>
#include <linux/vt_kern.h>
#include <linux/pid.h>
#include <reliefnt/console.h>
#include "../tty.h"

struct tty_driver *console_driver;
struct vc vc_cons[MAX_NR_CONSOLES];
int fg_console, last_console;
EXPORT_SYMBOL(vc_cons);
EXPORT_SYMBOL(fg_console);

/** @brief Report whether a zero-based console has backing state. */
int vc_cons_allocated(unsigned int console)
{
    return console < MAX_NR_CONSOLES && vc_cons[console].d != NULL;
}
EXPORT_SYMBOL(vc_cons_allocated);

static void vc_port_destruct(struct tty_port *port)
{
    struct vc_data *vc = container_of(port, struct vc_data, port);
    put_pid(vc->vt_pid);
    kfree(vc);
}

static const struct tty_port_operations vc_port_ops = {
    .destruct = vc_port_destruct,
};

/** @brief Allocate the console state and input port on first use. */
int vc_allocate(unsigned int console)
{
    if (console >= MAX_NR_CONSOLES) return -ENXIO;
    if (vc_cons_allocated(console)) return 0;
    struct vc_data *vc = kzalloc(sizeof(*vc), GFP_KERNEL);
    if (!vc) return -ENOMEM;
    tty_port_init(&vc->port);
    vc->port.ops = &vc_port_ops;
    vc->vc_num = console;
    console_vt_dimensions(&vc->vc_cols, &vc->vc_rows);
    vc->vc_size_row = vc->vc_cols * 2;
    vc->vc_cell_height = 16;
    vc->vc_scan_lines = vc->vc_rows * vc->vc_cell_height;
    vc->vc_mode = KD_TEXT;
    vc->vt_mode.mode = VT_AUTO;
    vc->vt_newvt = -1;
    vt_reset_unicode(console);
    vc_cons[console].d = vc;
    return 0;
}

/** @brief Detach an unused console. Callers drop the returned port reference. */
struct vc_data *vc_deallocate(unsigned int console)
{
    if (!vc_cons_allocated(console)) return NULL;
    struct vc_data *vc = vc_cons[console].d;
    vc_cons[console].d = NULL;
    console_vt_deallocate(console + 1);
    return vc;
}

static int con_install(struct tty_driver *driver, struct tty_struct *tty)
{
    int rc = vc_allocate(tty->index);
    if (rc) return rc;
    rc = tty_standard_install(driver, tty);
    if (rc) return rc;
    struct vc_data *vc = vc_cons[tty->index].d;
    tty->port = tty_port_get(&vc->port);
    tty->driver_data = vc;
    tty->winsize.ws_row = vc->vc_rows;
    tty->winsize.ws_col = vc->vc_cols;
    return 0;
}

static int con_open(struct tty_struct *tty, struct file *file)
{
    return tty_port_open(tty->port, tty, file);
}

static void con_close(struct tty_struct *tty, struct file *file)
{
    tty_port_close(tty->port, tty, file);
}

static void con_cleanup(struct tty_struct *tty)
{
    tty_port_put(tty->port);
    tty->port = NULL;
    tty->driver_data = NULL;
}

static ssize_t con_write(struct tty_struct *tty, const u8 *bytes, size_t len)
{
    if (tty->flow.stopped || tty->flow.tco_stopped) return 0;
    console_vt_append(tty->index + 1, (const char *)bytes, len);
    return len;
}

static void con_flush_chars(struct tty_struct *tty)
{
    console_vt_flush(tty->index + 1);
}

static unsigned int con_write_room(struct tty_struct *tty)
{
    return tty->flow.stopped || tty->flow.tco_stopped ? 0 : 32768;
}

void respond_string(uint32_t number, const char *bytes, size_t len)
{
    if (!vc_cons_allocated(number - 1)) return;
    struct tty_port *port = &vc_cons[number - 1].d->port;
    if (!port->tty) return;
    tty_insert_flip_string(port, (const u8 *)bytes, len);
    tty_flip_buffer_push(port);
}

static const struct tty_operations con_ops = {
    .install = con_install, .open = con_open, .close = con_close, .cleanup = con_cleanup,
    .write = con_write, .flush_chars = con_flush_chars,
    .write_room = con_write_room, .ioctl = vt_ioctl,
    .resize = tty_do_resize, .start = tty_wakeup,
};

static struct device *tty0dev;

static ssize_t active_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)dev;
    (void)attr;
    return sysfs_emit(buf, "tty%d\n", READ_ONCE(fg_console) + 1);
}
static DEVICE_ATTR_RO(active);
static struct attribute *tty0_attrs[] = { &dev_attr_active.attr, NULL };
ATTRIBUTE_GROUPS(tty0);

void vt_sysfs_notify(void)
{
    if (tty0dev) sysfs_notify(&tty0dev->kobj, NULL, "active");
}

static struct tty_driver *vt_console_device(struct console *con, int *index)
{
    *index = con->index ? con->index - 1 : READ_ONCE(fg_console);
    return *index < MAX_NR_CONSOLES ? console_driver : NULL;
}

static void vt_console_print(struct console *con, const char *text, unsigned int count)
{
    if (!con->index || con->index == READ_ONCE(fg_console) + 1)
        console_emit_display(text, count);
    else if (con->index <= MAX_NR_CONSOLES)
        console_vt_write(con->index, text, count);
}

static struct console vt_console_driver = {
    .name = "tty", .index = -1, .flags = CON_PRINTBUFFER,
    .write = vt_console_print, .device = vt_console_device,
};

static int __init vty_init(void)
{
    struct tty_driver *drv = tty_alloc_driver(MAX_NR_CONSOLES, TTY_DRIVER_REAL_RAW);
    if (IS_ERR(drv)) return PTR_ERR(drv);
    drv->driver_name = "console";
    drv->name = "tty";
    drv->name_base = 1;
    drv->major = TTY_MAJOR;
    drv->minor_start = 1;
    drv->type = TTY_DRIVER_TYPE_CONSOLE;
    drv->init_termios = tty_std_termios;
    tty_set_operations(drv, &con_ops);
    int rc = vc_allocate(0);
    if (rc) goto fail;
    rc = tty_register_driver(drv);
    if (rc) goto fail;
    console_driver = drv;
    rc = tty_register_auxiliary(MKDEV(TTY_MAJOR, 0), "tty0", &tty_fops, tty0_groups, &tty0dev);
    if (!rc) {
        register_console(&vt_console_driver);
        return 0;
    }
    console_driver = NULL;
    tty_unregister_driver(drv);
fail: ;
    struct vc_data *vc = vc_deallocate(0);
    if (vc) tty_port_put(&vc->port);
    tty_driver_kref_put(drv);
    return rc;
}
device_initcall(vty_init);

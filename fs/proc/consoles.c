/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/console.h>
#include <linux/init.h>
#include <linux/kdev_t.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/sprintf.h>
#include <linux/tty_driver.h>

/* /proc/consoles uses registration order, with the preferred device first.
 * Serialize device() against removal while resolving the current VT. */
static int show_consoles(struct seq_file *m, void *unused)
{
    (void)unused;
    struct console *con;
    console_list_lock();
    for_each_console(con) {
        char name[32];
        int index = con->index;
        struct tty_driver *driver = con->device ? con->device(con, &index) : NULL;
        snprintf(name, sizeof(name), "%s%d", con->name, con->index);
        int f = con->flags;
        seq_printf(m, "%-20s %c%c%c (%c%c%c%c%c%c%c)",
                   name, con->read ? 'R' : '-', con->write || (f & CON_NBCON) ? 'W' : '-',
                   con->unblank ? 'U' : '-', f & CON_ENABLED ? 'E' : ' ',
                   f & CON_CONSDEV ? 'C' : ' ', f & CON_BOOT ? 'B' : ' ',
                   f & CON_NBCON ? 'N' : ' ', f & CON_PRINTBUFFER ? 'p' : ' ',
                   f & CON_BRL ? 'b' : ' ', f & CON_ANYTIME ? 'a' : ' ');
        if (driver) seq_printf(m, " %4d:%d", driver->major, driver->minor_start + index);
        seq_putc(m, '\n');
    }
    console_list_unlock();
    return 0;
}

static int __init proc_consoles_init(void)
{
    return proc_create_single("consoles", 0, NULL, show_consoles) ? 0 : -ENOMEM;
}
fs_initcall(proc_consoles_init);

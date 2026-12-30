/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>

static void *int_seq_start(struct seq_file *m, loff_t *pos)
{
    (void)m;
    return *pos <= nr_irqs ? pos : NULL;
}

static void *int_seq_next(struct seq_file *m, void *v, loff_t *pos)
{
    (void)v;
    ++*pos;
    return int_seq_start(m, pos);
}

static void int_seq_stop(struct seq_file *m, void *v)
{
    (void)m;
    (void)v;
}

static const struct seq_operations int_seq_ops = {
    .start = int_seq_start, .next = int_seq_next,
    .stop = int_seq_stop, .show = show_interrupts,
};

static int __init proc_interrupts_init(void)
{
    return proc_create_seq("interrupts", 0, NULL, &int_seq_ops) ? 0 : -ENOMEM;
}
fs_initcall(proc_interrupts_init);

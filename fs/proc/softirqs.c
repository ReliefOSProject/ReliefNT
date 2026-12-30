/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kernel_stat.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/smp.h>

static int show_softirqs(struct seq_file *seq, void *v)
{
    unsigned int cpu;
    (void)v;
    seq_puts(seq, "                    ");
    for_each_possible_cpu(cpu) seq_printf(seq, "CPU%-8u", cpu);
    seq_putc(seq, '\n');
    for (unsigned int nr = 0; nr < NR_SOFTIRQS; ++nr) {
        seq_printf(seq, "%12s:", softirq_to_name[nr]);
        for_each_possible_cpu(cpu) seq_printf(seq, " %10u", kstat_softirqs_cpu(nr, cpu));
        seq_putc(seq, '\n');
    }
    return 0;
}

static int __init proc_softirqs_init(void)
{
    return proc_create_single("softirqs", 0, NULL, show_softirqs) ? 0 : -ENOMEM;
}
fs_initcall(proc_softirqs_init);

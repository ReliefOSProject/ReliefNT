/* SPDX-License-Identifier: Apache-2.0 */
#include "internals.h"
#include <linux/seq_file.h>
#include <linux/msi.h>
#include <linux/proc_fs.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/sprintf.h>

/** @brief Render logical IRQs with the chip, hardware source, trigger flow and
 * current handler names. Hold the registry lock only for a single record. */
int show_interrupts(struct seq_file *p, void *v)
{
    unsigned int irq = *(loff_t *)v;
    unsigned int cpu;
    int width = 3;
    for (int n = nr_irqs; n >= 1000; n /= 10) ++width;
    if (!irq) {
        seq_printf(p, "%*s", width + 8, "");
        for_each_online_cpu(cpu) seq_printf(p, "CPU%-8u", cpu);
        seq_putc(p, '\n');
    }
    if (irq >= (unsigned int)nr_irqs) return arch_show_interrupts(p, width);

    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *desc = irq_desc_lookup(irq);
    if (desc && !desc->retiring && (desc->action || READ_ONCE(desc->tot_count))) {
        struct irq_data *data = &desc->irq_data;
        seq_printf(p, "%*u:", width, irq);
        for_each_online_cpu(cpu) seq_printf(p, " %10u", irq_desc_kstat_cpu(desc, cpu));
        seq_printf(p, " %8s", data->chip && data->chip->name ? data->chip->name : "none");
        if (data->domain) seq_printf(p, " %lu", data->hwirq);
        if (desc->name) seq_printf(p, "-%-8s", desc->name);
        for (struct irqaction *a = desc->action; a; a = a->next)
            seq_printf(p, "%s%s", a == desc->action ? "  " : ", ", a->name ? a->name : "");
        seq_putc(p, '\n');
    }
    spin_unlock_irqrestore(&irq_lock, flags);
    return 0;
}

static struct proc_dir_entry *root_irq_dir;

enum affinity_view { AFFINITY, AFFINITY_LIST, EFFECTIVE, EFFECTIVE_LIST, HINT };

static int show_irq_affinity(struct seq_file *m, enum affinity_view view)
{
    struct irq_desc *desc = m->private;
    struct cpumask mask;
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    const struct cpumask *src = irq_default_affinity;
    if (desc) {
        if (view == HINT) src = desc->affinity_hint;
        else if (view == EFFECTIVE || view == EFFECTIVE_LIST)
            src = irq_data_get_effective_affinity_mask(&desc->irq_data);
        else src = irq_data_get_affinity_mask(&desc->irq_data);
    }
    if (src) cpumask_copy(&mask, src);
    else cpumask_clear(&mask);
    spin_unlock_irqrestore(&irq_lock, flags);
    if (view == AFFINITY_LIST || view == EFFECTIVE_LIST)
        seq_printf(m, "%*pbl\n", cpumask_pr_args(&mask));
    else seq_printf(m, "%*pb\n", cpumask_pr_args(&mask));
    return 0;
}

static int irq_affinity_proc_show(struct seq_file *m, void *v)
{
    (void)v;
    return show_irq_affinity(m, AFFINITY);
}

static int irq_affinity_list_proc_show(struct seq_file *m, void *v)
{
    (void)v;
    return show_irq_affinity(m, AFFINITY_LIST);
}

static int irq_effective_affinity_proc_show(struct seq_file *m, void *v)
{
    (void)v;
    return show_irq_affinity(m, EFFECTIVE);
}

static int irq_effective_affinity_list_proc_show(struct seq_file *m, void *v)
{
    (void)v;
    return show_irq_affinity(m, EFFECTIVE_LIST);
}

static int irq_affinity_hint_proc_show(struct seq_file *m, void *v)
{
    (void)v;
    return show_irq_affinity(m, HINT);
}

static int irq_node_proc_show(struct seq_file *m, void *v)
{
    (void)v;
    struct irq_desc *desc = m->private;
    seq_printf(m, "%d\n", desc->irq_common_data.node);
    return 0;
}

static int irq_spurious_proc_show(struct seq_file *m, void *v)
{
    (void)v;
    struct irq_desc *desc = m->private;
    seq_printf(m, "count %u\nunhandled %u\nlast_unhandled %u ms\n",
               READ_ONCE(desc->irq_count), READ_ONCE(desc->irqs_unhandled),
               jiffies_to_msecs(READ_ONCE(desc->last_unhandled)));
    return 0;
}

static int irq_affinity_proc_open(struct inode *inode, struct file *file)
{
    return single_open(file, irq_affinity_proc_show, pde_data(inode));
}

static int irq_affinity_list_proc_open(struct inode *inode, struct file *file)
{
    return single_open(file, irq_affinity_list_proc_show, pde_data(inode));
}

static ssize_t write_irq_affinity(struct file *file, const char __user *buf, size_t count, bool list)
{
    struct irq_desc *desc = pde_data(file_inode(file));
    if (desc && (!irq_can_set_affinity(desc->irq_data.irq) || irqd_affinity_is_managed(&desc->irq_data)))
        return -EIO;
    if (count > INT32_MAX) return -E2BIG;
    struct cpumask mask;
    int rc = list ? cpumask_parselist_user(buf, count, &mask) : cpumask_parse_user(buf, count, &mask);
    if (rc) return rc;
    if (!cpumask_intersects(&mask, cpu_online_mask)) {
        if (!desc || !cpumask_empty(&mask)) return -EINVAL;
        cpumask_copy(&mask, irq_default_affinity);
    }
    if (desc) rc = irq_set_affinity(desc->irq_data.irq, &mask);
    else {
        unsigned long flags;
        spin_lock_irqsave(&irq_lock, flags);
        cpumask_copy(irq_default_affinity, &mask);
        spin_unlock_irqrestore(&irq_lock, flags);
    }
    return rc ? (ssize_t)rc : (ssize_t)count;
}

static ssize_t irq_affinity_proc_write(struct file *file, const char __user *buf,
                                        size_t count, loff_t *pos)
{
    (void)pos;
    return write_irq_affinity(file, buf, count, false);
}

static ssize_t irq_affinity_list_proc_write(struct file *file, const char __user *buf,
                                             size_t count, loff_t *pos)
{
    (void)pos;
    return write_irq_affinity(file, buf, count, true);
}

static const struct proc_ops irq_affinity_proc_ops = {
    .proc_open = irq_affinity_proc_open, .proc_read_iter = seq_read_iter,
    .proc_write = irq_affinity_proc_write, .proc_lseek = seq_lseek, .proc_release = single_release,
};
static const struct proc_ops irq_affinity_list_proc_ops = {
    .proc_open = irq_affinity_list_proc_open, .proc_read_iter = seq_read_iter,
    .proc_write = irq_affinity_list_proc_write, .proc_lseek = seq_lseek, .proc_release = single_release,
};

void register_handler_proc(unsigned int irq, struct irqaction *action)
{
    if (!root_irq_dir || !action->name || action->dir) return;
    struct irq_desc *desc = irq_to_desc(irq);
    if (desc && desc->dir && !strchr(action->name, '/'))
        action->dir = proc_mkdir(action->name, desc->dir);
}

void unregister_handler_proc(unsigned int irq, struct irqaction *action)
{
    (void)irq;
    proc_remove(action->dir);
    action->dir = NULL;
}

void register_irq_proc(unsigned int irq, struct irq_desc *desc)
{
    if (!root_irq_dir || !desc->irq_data.chip || desc->dir) return;
    char name[16];
    snprintf(name, sizeof(name), "%u", irq);
    struct proc_dir_entry *dir = proc_mkdir(name, root_irq_dir);
    if (!dir) return;
    desc->dir = dir;
    proc_create_data("smp_affinity", 0644, dir, &irq_affinity_proc_ops, desc);
    proc_create_data("smp_affinity_list", 0644, dir, &irq_affinity_list_proc_ops, desc);
    proc_create_single_data("effective_affinity", 0444, dir, irq_effective_affinity_proc_show, desc);
    proc_create_single_data("effective_affinity_list", 0444, dir, irq_effective_affinity_list_proc_show, desc);
    proc_create_single_data("affinity_hint", 0444, dir, irq_affinity_hint_proc_show, desc);
    proc_create_single_data("node", 0444, dir, irq_node_proc_show, desc);
    proc_create_single_data("spurious", 0444, dir, irq_spurious_proc_show, desc);
}

void unregister_irq_proc(unsigned int irq, struct irq_desc *desc)
{
    (void)irq;
    proc_remove(desc->dir);
    desc->dir = NULL;
}

static int __init init_irq_proc(void)
{
    root_irq_dir = proc_mkdir("irq", NULL);
    if (!root_irq_dir) return -ENOMEM;
    proc_create("default_smp_affinity", 0644, root_irq_dir, &irq_affinity_proc_ops);
    unsigned int irq;
    struct irq_desc *desc;
    for_each_irq_desc(irq, desc) {
        register_irq_proc(irq, desc);
        for (struct irqaction *a = desc->action; a; a = a->next) register_handler_proc(irq, a);
    }
    return 0;
}
fs_initcall(init_irq_proc);

/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/irqdomain.h>
#include <linux/msi.h>
#include <linux/bitmap.h>
#include <asm/apic.h>

struct irq_domain *x86_vector_domain;
static DECLARE_BITMAP(assigned, NR_VECTORS);

/* Allocate aligned blocks for multi-message MSI. MSI-X requests independent
 * entries, so fragmentation never makes a free single vector unusable. */
static int reserve_vectors(unsigned int count)
{
    if (!count || count > 32 || (count & (count - 1))) return -EINVAL;
    unsigned int first = (FIRST_DEVICE_VECTOR + count - 1) & ~(count - 1);
    for (; first + count <= FIRST_SYSTEM_VECTOR; first += count) {
        if (find_next_bit(assigned, first + count, first) < first + count) continue;
        for (unsigned int i = 0; i < count; ++i) set_bit(first + i, assigned);
        return first;
    }
    return -ENOSPC;
}

static int select_cpu(const struct cpumask *mask, bool force)
{
    unsigned int cpu;
    for_each_cpu(cpu, mask)
        if ((force || cpu_online(cpu)) && apic_cpu_id_at(cpu) < 256) return cpu;
    return -EINVAL;
}

static int apic_set_affinity(struct irq_data *d, const struct cpumask *mask, bool force)
{
    int cpu = select_cpu(mask, force);
    if (cpu < 0) return cpu;
    irq_data_update_effective_affinity(d, cpumask_of(cpu));
    return IRQ_SET_MASK_OK;
}

static void apic_compose_msi_msg(struct irq_data *d, struct msi_msg *msg)
{
    unsigned int cpu = cpumask_first(irq_data_get_effective_affinity_mask(d));
    u32 apicid = cpu < nr_cpu_ids ? apic_cpu_id_at(cpu) : apic_bsp_id();
    *msg = (struct msi_msg){ .address_lo = 0xfee00000U | (apicid << 12), .data = d->hwirq };
}

static const struct irq_chip lapic_controller = {
    .name = "APIC", .irq_compose_msi_msg = apic_compose_msi_msg,
    .irq_set_affinity = apic_set_affinity,
};

static int x86_vector_alloc_irqs(struct irq_domain *domain, unsigned int base,
                                 unsigned int count, void *arg)
{
    struct irq_alloc_info *info = arg;
    if (!apic_enabled()) return -ENODEV;
    struct irq_data *first = irq_get_irq_data(base);
    int cpu = select_cpu(irq_data_get_affinity_mask(first), false);
    if (cpu < 0) cpu = select_cpu(cpu_online_mask, false);
    if (cpu < 0) return -ENODEV;
    int vector;
    if (info && info->type == X86_IRQ_ALLOC_TYPE_IOAPIC && base < 16) {
        if (count != 1 || test_and_set_bit(ISA_IRQ_VECTOR(base), assigned)) return -EBUSY;
        vector = ISA_IRQ_VECTOR(base);
    } else vector = reserve_vectors(count);
    if (vector < 0) return vector;
    for (unsigned int i = 0; i < count; ++i) {
        irq_domain_set_hwirq_and_chip(domain, base + i, vector + i, &lapic_controller, NULL);
        irq_data_update_effective_affinity(irq_get_irq_data(base + i), cpumask_of(cpu));
    }
    return 0;
}

static void x86_vector_free_irqs(struct irq_domain *domain, unsigned int base, unsigned int count)
{
    for (unsigned int i = 0; i < count; ++i) {
        struct irq_data *d = irq_domain_get_irq_data(domain, base + i);
        clear_bit(d->hwirq, assigned);
        irq_domain_reset_irq_data(d);
    }
}

static const struct irq_domain_ops x86_vector_domain_ops = {
    .alloc = x86_vector_alloc_irqs, .free = x86_vector_free_irqs,
};

int arch_early_irq_init(void)
{
    if (x86_vector_domain) return 0;
    set_bit(IA32_SYSCALL_VECTOR, assigned);
    x86_vector_domain = irq_domain_create_hierarchy(NULL, IRQ_DOMAIN_FLAG_MSI_PARENT,
                                                    NR_VECTORS, NULL, &x86_vector_domain_ops, NULL);
    if (!x86_vector_domain) return -ENOMEM;
    x86_vector_domain->name = "VECTOR";
    return 0;
}

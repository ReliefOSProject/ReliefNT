/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/apic.h>
#include <asm/io_apic.h>
#include <linux/acpi.h>
#include <linux/irqdesc.h>
#include <linux/io.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/compiler.h>
#include <reliefnt/mm.h>
#include <reliefnt/paging.h>

#define IO_APIC_REDIR_BASE 0x10
#define IO_APIC_REDIR_MAX ((256 - IO_APIC_REDIR_BASE) / 2)

struct ioapic {
    unsigned int nr_registers;
    u32 id, address;
    void __iomem *base;
    struct mp_ioapic_gsi gsi_config;
    struct ioapic_domain_cfg irqdomain_cfg;
    struct irq_domain *irqdomain;
};

struct mp_chip_data {
    struct IO_APIC_route_entry entry;
    unsigned int count;
    bool isa_irq;
};

static struct ioapic ioapics[MAX_IO_APICS];
int nr_ioapics;
u32 gsi_top;
static DEFINE_RAW_SPINLOCK(ioapic_lock);
static DEFINE_MUTEX(ioapic_mutex);

/* IOREGSEL and IOWIN form a single shared address/data transaction. */
static u32 io_apic_read(struct ioapic *io, unsigned int index)
{
    writel(index, io->base);
    return readl(io->base + 0x10);
}

static void io_apic_write(struct ioapic *io, unsigned int index, u32 value)
{
    writel(index, io->base);
    writel(value, io->base + 0x10);
}

/* Preserve the old destination until the pin has been masked. */
static void ioapic_write_entry(struct irq_data *d, struct IO_APIC_route_entry entry)
{
    struct ioapic *io = d->domain->host_data;
    unsigned int reg = IO_APIC_REDIR_BASE + 2 * d->hwirq;
    u32 old = io_apic_read(io, reg);
    if (!(old & (1U << 16))) io_apic_write(io, reg, old | (1U << 16));
    io_apic_write(io, reg + 1, entry.w2);
    io_apic_write(io, reg, entry.w1);
    io_apic_read(io, reg);
}

static void set_ioapic_mask(struct irq_data *d, bool masked)
{
    struct ioapic *io = d->domain->host_data;
    struct mp_chip_data *cd = d->chip_data;
    unsigned int reg = IO_APIC_REDIR_BASE + 2 * d->hwirq;
    unsigned long flags;
    raw_spin_lock_irqsave(&ioapic_lock, flags);
    cd->entry.masked = masked;
    io_apic_write(io, reg, cd->entry.w1);
    io_apic_read(io, reg);
    raw_spin_unlock_irqrestore(&ioapic_lock, flags);
}

static void mask_ioapic_irq(struct irq_data *d) { set_ioapic_mask(d, true); }
static void unmask_ioapic_irq(struct irq_data *d) { set_ioapic_mask(d, false); }

static int ioapic_setup_msg_from_msi(struct irq_data *d)
{
    struct mp_chip_data *cd = d->chip_data;
    unsigned int cpu = cpumask_first(irq_data_get_effective_affinity_mask(d));
    if (cpu >= nr_cpu_ids || apic_cpu_id_at(cpu) > 255) return -EINVAL;
    unsigned long flags;
    raw_spin_lock_irqsave(&ioapic_lock, flags);
    cd->entry.vector = d->parent_data->hwirq;
    cd->entry.destid_0_7 = apic_cpu_id_at(cpu);
    ioapic_write_entry(d, cd->entry);
    raw_spin_unlock_irqrestore(&ioapic_lock, flags);
    return 0;
}

static int ioapic_set_affinity(struct irq_data *d, const struct cpumask *mask, bool force)
{
    struct irq_data *parent = d->parent_data;
    int rc = parent->chip->irq_set_affinity(parent, mask, force);
    if (rc < 0) return rc;
    int error = ioapic_setup_msg_from_msi(d);
    return error ? error : rc;
}

static const struct irq_chip ioapic_chip = {
    .name = "IO-APIC",
    .irq_mask = mask_ioapic_irq,
    .irq_unmask = unmask_ioapic_irq,
    .irq_set_affinity = ioapic_set_affinity,
};

int mp_register_ioapic(int id, u32 address, u32 gsi_base, struct ioapic_domain_cfg *cfg)
{
    if (nr_ioapics == MAX_IO_APICS) return -ENOSPC;
    if (!address || (address & 4095)) return -EINVAL;
    for (int i = 0; i < nr_ioapics; ++i)
        if (address == ioapics[i].address || gsi_base == ioapics[i].gsi_config.gsi_base)
            return -EEXIST;
    struct ioapic *io = &ioapics[nr_ioapics++];
    io->id = id;
    io->address = address;
    io->gsi_config.gsi_base = gsi_base;
    if (cfg) io->irqdomain_cfg = *cfg;
    else {
        io->irqdomain_cfg.type = IOAPIC_DOMAIN_LEGACY;
        io->irqdomain_cfg.ops = &mp_ioapic_irqdomain_ops;
    }
    return 0;
}

void io_apic_init_mappings(void)
{
    for (int i = 0; i < nr_ioapics; ++i) {
        struct ioapic *io = &ioapics[i];
        if (!paging_mmio_uncached(io->address, 4096)) continue;
        io->base = mm_phys_to_virt(io->address);
        if (!io->base) continue;
        u32 version = io_apic_read(io, 1);
        unsigned int count = 1 + ((version >> 16) & 255);
        u32 base = io->gsi_config.gsi_base;
        if (version == UINT32_MAX || count > IO_APIC_REDIR_MAX || base > UINT32_MAX - count) {
            io->base = NULL;
            continue;
        }
        io->nr_registers = count;
        io->gsi_config.gsi_end = base + count - 1;
        if (gsi_top < base + count) gsi_top = base + count;
    }
}

int mp_find_ioapic(u32 gsi)
{
    for (int i = 0; i < nr_ioapics; ++i) {
        struct ioapic *io = &ioapics[i];
        if (io->base && gsi >= io->gsi_config.gsi_base && gsi <= io->gsi_config.gsi_end)
            return i;
    }
    return -ENODEV;
}

int mp_find_ioapic_pin(int ioapic, u32 gsi)
{
    if (ioapic < 0 || ioapic >= nr_ioapics) return -EINVAL;
    struct ioapic *io = &ioapics[ioapic];
    u32 pin = gsi - io->gsi_config.gsi_base;
    return pin < io->nr_registers ? (int)pin : -EINVAL;
}

static void mp_setup_pin(struct irq_domain *domain, unsigned int irq,
                         struct mp_chip_data *cd, const struct ioapic_alloc_info *attr)
{
    cd->entry.is_level = attr->is_level;
    cd->entry.active_low = attr->active_low;
    cd->entry.masked = 1;
    irq_domain_set_info(domain, irq, attr->pin, &ioapic_chip, cd,
                        attr->is_level ? handle_fasteoi_irq : handle_edge_irq,
                        NULL, attr->is_level ? "fasteoi" : "edge");
    struct irq_data *data = irq_domain_get_irq_data(domain, irq);
    if (attr->is_level) {
        irqd_set_trigger_type(data, attr->active_low ? IRQ_TYPE_LEVEL_LOW : IRQ_TYPE_LEVEL_HIGH);
        data->common->state_use_accessors |= IRQD_LEVEL;
    } else {
        irqd_set_trigger_type(data, attr->active_low ? IRQ_TYPE_EDGE_FALLING : IRQ_TYPE_EDGE_RISING);
        data->common->state_use_accessors &= ~IRQD_LEVEL;
    }
}

int mp_irqdomain_alloc(struct irq_domain *domain, unsigned int virq, unsigned int count, void *arg)
{
    struct irq_alloc_info *info = arg;
    if (count != 1 || !info || info->type != X86_IRQ_ALLOC_TYPE_IOAPIC) return -EINVAL;
    struct mp_chip_data *cd = kzalloc(sizeof(*cd), GFP_KERNEL);
    if (!cd) return -ENOMEM;
    int rc = irq_domain_alloc_irqs_parent(domain, virq, 1, info);
    if (rc) goto free;
    cd->isa_irq = virq < 16;
    cd->count = cd->isa_irq ? 0 : 1;
    mp_setup_pin(domain, virq, cd, &info->ioapic);
    rc = ioapic_setup_msg_from_msi(irq_get_irq_data(virq));
    if (!rc) return 0;
    irq_domain_free_irqs_parent(domain, virq, 1);
free:
    kfree(cd);
    return rc;
}

void mp_irqdomain_free(struct irq_domain *domain, unsigned int virq, unsigned int count)
{
    struct irq_data *d = irq_domain_get_irq_data(domain, virq);
    mask_ioapic_irq(d);
    kfree(d->chip_data);
    irq_domain_reset_irq_data(d);
    irq_domain_free_irqs_parent(domain, virq, count);
}

const struct irq_domain_ops mp_ioapic_irqdomain_ops = {
    .alloc = mp_irqdomain_alloc,
    .free = mp_irqdomain_free,
};

static struct irq_domain *mp_ioapic_domain(u32 gsi, int *pin)
{
    int idx = mp_find_ioapic(gsi);
    if (idx < 0) return NULL;
    *pin = mp_find_ioapic_pin(idx, gsi);
    return *pin < 0 ? NULL : ioapics[idx].irqdomain;
}

/** @brief Map one system interrupt. ISA routes keep their legacy IRQ numbers.
 * Only idle, unclaimed pins may change electrical characteristics. */
int mp_map_gsi_to_irq(u32 gsi, unsigned int flags, struct irq_alloc_info *info)
{
    int pin;
    struct irq_domain *domain = mp_ioapic_domain(gsi, &pin);
    if (!domain) return -ENODEV;
    mutex_lock(&ioapic_mutex);
    unsigned int irq;
    struct irq_desc *desc = __irq_resolve_mapping(domain, pin, &irq);
    int result = desc ? (int)irq : -ENOENT;
    if (!(flags & IOAPIC_MAP_ALLOC)) goto out;
    struct irq_alloc_info local = { .ioapic = { .node = -1 } };
    if (!info) info = &local;
    info->type = X86_IRQ_ALLOC_TYPE_IOAPIC;
    info->ioapic.pin = pin;
    if (!info->ioapic.valid) {
        int level = gsi >= 16, low = gsi >= 16;
        acpi_get_override_irq(gsi, &level, &low);
        info->ioapic.is_level = level;
        info->ioapic.active_low = low;
        info->ioapic.valid = 1;
    }
    if (!desc) {
        result = irq_domain_alloc_irqs(domain, 1, info->ioapic.node, info);
        goto out;
    }
    struct mp_chip_data *cd = desc->irq_data.chip_data;
    if (cd->entry.is_level != info->ioapic.is_level || cd->entry.active_low != info->ioapic.active_low) {
        if (cd->count || READ_ONCE(desc->action)) { result = -EBUSY; goto out; }
        mp_setup_pin(domain, irq, cd, &info->ioapic);
        result = ioapic_setup_msg_from_msi(&desc->irq_data);
        if (result) goto out;
        result = irq;
    }
    ++cd->count;
out:
    mutex_unlock(&ioapic_mutex);
    return result;
}

void mp_unmap_irq(int irq)
{
    mutex_lock(&ioapic_mutex);
    struct irq_desc *desc = irq_to_desc(irq);
    if (desc && desc->irq_data.chip == &ioapic_chip) {
        struct mp_chip_data *cd = desc->irq_data.chip_data;
        if (cd->count && !--cd->count && !cd->isa_irq && !desc->action)
            irq_domain_free_irqs(irq, 1);
    }
    mutex_unlock(&ioapic_mutex);
}

void setup_IO_APIC(void)
{
    for (int i = 0; i < nr_ioapics; ++i) {
        struct ioapic *io = &ioapics[i];
        if (!io->base || !io->nr_registers) continue;
        io->irqdomain = irq_domain_create_hierarchy(x86_vector_domain, 0, io->nr_registers, NULL,
                                                    io->irqdomain_cfg.ops, io);
        if (!io->irqdomain) continue;
        io->irqdomain->name = "IO-APIC";
        io->irqdomain->bus_token = DOMAIN_BUS_WIRED;
        for (unsigned int pin = 0; pin < io->nr_registers; ++pin) {
            unsigned int reg = IO_APIC_REDIR_BASE + 2 * pin;
            u32 old = io_apic_read(io, reg);
            if (((old >> 8) & 7) != 2) io_apic_write(io, reg, old | (1U << 16));
        }
    }
    for (unsigned int irq = 0; irq < 16; ++irq) {
        if (irq == 2) continue;
        u32 gsi;
        if (acpi_isa_irq_to_gsi(irq, &gsi)) continue;
        int pin;
        struct irq_domain *domain = mp_ioapic_domain(gsi, &pin);
        if (!domain) {
            if (!irq) return;
            continue;
        }
        int level = 0, low = 0;
        acpi_get_override_irq(gsi, &level, &low);
        struct irq_alloc_info info = {
            .type = X86_IRQ_ALLOC_TYPE_IOAPIC,
            .ioapic = { .pin = pin, .node = -1, .valid = 1, .active_low = low, .is_level = level },
        };
        int rc = __irq_domain_alloc_irqs(domain, irq, 1, -1, &info, true, NULL);
        if (!irq) {
            if (rc < 0) return;
            acpi_irq_model = ACPI_IRQ_MODEL_IOAPIC;
        }
    }
}

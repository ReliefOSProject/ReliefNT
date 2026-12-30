/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/sprintf.h>

static DEFINE_RAW_SPINLOCK(pci_intx_lock);

/** @brief Change only the command register interrupt disable bit. */
void pci_intx(struct pci_dev *dev, int enable)
{
    unsigned long flags;
    u16 cmd;
    raw_spin_lock_irqsave(&pci_intx_lock, flags);
    if (!pci_read_config_word(dev, PCI_COMMAND, &cmd) && cmd != UINT16_MAX) {
        u16 new = enable ? cmd & ~PCI_COMMAND_INTX_DISABLE : cmd | PCI_COMMAND_INTX_DISABLE;
        if (cmd != new) pci_write_config_word(dev, PCI_COMMAND, new);
    }
    raw_spin_unlock_irqrestore(&pci_intx_lock, flags);
}
EXPORT_SYMBOL_GPL(pci_intx);

static bool pci_check_and_set_intx_mask(struct pci_dev *dev, bool mask)
{
    unsigned long flags;
    u32 status;
    bool changed = false;
    raw_spin_lock_irqsave(&pci_intx_lock, flags);
    if (!pci_read_config_dword(dev, PCI_COMMAND, &status) && status != UINT32_MAX &&
        !!(status & (PCI_STATUS_INTERRUPT << 16)) == mask) {
        u16 cmd = status;
        u16 new = mask ? cmd | PCI_COMMAND_INTX_DISABLE : cmd & ~PCI_COMMAND_INTX_DISABLE;
        changed = cmd == new || !pci_write_config_word(dev, PCI_COMMAND, new);
    }
    raw_spin_unlock_irqrestore(&pci_intx_lock, flags);
    return changed;
}

bool pci_check_and_mask_intx(struct pci_dev *dev)
{
    return pci_check_and_set_intx_mask(dev, true);
}
EXPORT_SYMBOL_GPL(pci_check_and_mask_intx);

bool pci_check_and_unmask_intx(struct pci_dev *dev)
{
    return pci_check_and_set_intx_mask(dev, false);
}
EXPORT_SYMBOL_GPL(pci_check_and_unmask_intx);

/** @brief Register a PCI vector by table index and retain its name until pci_free_irq(). */
int pci_request_irq(struct pci_dev *dev, unsigned int nr, irq_handler_t handler,
                    irq_handler_t thread_fn, void *dev_id, const char *fmt, ...)
{
    int irq = pci_irq_vector(dev, nr);
    if (irq < 0) return irq;
    va_list ap;
    va_start(ap, fmt);
    char *name = kvasprintf(GFP_KERNEL, fmt, ap);
    va_end(ap);
    if (!name) return -ENOMEM;
    unsigned long flags = IRQF_SHARED | (handler ? 0 : IRQF_ONESHOT);
    int rc = request_threaded_irq(irq, handler, thread_fn, flags, name, dev_id);
    if (rc) kfree(name);
    return rc;
}
EXPORT_SYMBOL(pci_request_irq);

void pci_free_irq(struct pci_dev *dev, unsigned int nr, void *dev_id)
{
    int irq = pci_irq_vector(dev, nr);
    if (irq >= 0) kfree(free_irq(irq, dev_id));
}
EXPORT_SYMBOL(pci_free_irq);

/** @brief Rotate an INTx pin across one PCI bridge, accounting for ARI. */
u8 pci_swizzle_interrupt_pin(const struct pci_dev *dev, u8 pin)
{
    unsigned int slot = pci_ari_enabled(dev->bus) ? 0 : PCI_SLOT(dev->devfn);
    return 1 + ((slot + pin - 1) & 3);
}

/** @brief Return the root slot and update the caller's interrupt pin. */
u8 pci_common_swizzle(struct pci_dev *dev, u8 *pin)
{
    while (!pci_is_root_bus(dev->bus)) {
        *pin = pci_swizzle_interrupt_pin(dev, *pin);
        dev = pci_upstream_bridge(dev);
    }
    return PCI_SLOT(dev->devfn);
}
EXPORT_SYMBOL_GPL(pci_common_swizzle);

/** @brief Resolve the pin and device visible to the host bridge. */
int pci_get_interrupt_pin(struct pci_dev *dev, struct pci_dev **bridge)
{
    u8 pin = dev->pin;
    if (!pin) return -1;
    while (!pci_is_root_bus(dev->bus)) {
        pin = pci_swizzle_interrupt_pin(dev, pin);
        dev = pci_upstream_bridge(dev);
    }
    *bridge = dev;
    return pin;
}

/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/pci.h>
#include <reliefnt/pci_irq.h>

/* The platform never routes a retired vector to another function. Pinning the
 * action separately lets a driver free and re-request it without releasing MSI. */
struct pci_irq_action {
    struct pci_dev *pdev;
    struct module *owner;
    irq_handler_t handler;
    const char *name;
    void *cookie;
    unsigned int irq, active;
    bool draining, retiring;
};

static DEFINE_SPINLOCK(irq_lock);
static struct pci_irq_action actions[PLATFORM_PCI_IRQ_COUNT];

static struct pci_irq_action *find_action(unsigned int irq)
{
    unsigned int slot = platform_pci_irq_slot(irq);
    if (!irq || slot >= PLATFORM_PCI_IRQ_COUNT || actions[slot].irq != irq)
        return NULL;
    return &actions[slot];
}

/** @brief Admit one hard IRQ without holding a core lock across driver code.
 * @param context Bound function retained until the platform has drained the vector.
 */
static void dispatch(void *context)
{
    struct pci_dev *dev = context;
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct pci_irq_action *action = find_action(dev->irq);
    if (!action || action->pdev != dev || !action->handler || action->retiring) {
        spin_unlock_irqrestore(&irq_lock, flags);
        return;
    }
    irq_handler_t handler = action->handler;
    void *cookie = action->cookie;
    struct module *owner = action->owner;
    ++action->active;
    spin_unlock_irqrestore(&irq_lock, flags);

    if (module_execution_get(owner)) {
        handler(action->irq, cookie);
        module_execution_put(owner);
    }
    spin_lock_irqsave(&irq_lock, flags);
    --action->active;
    spin_unlock_irqrestore(&irq_lock, flags);
}

/** @brief Allocate a single message vector on an exclusively owned, masked function.
 * @return Number of vectors or negative errno. No routing exists for legacy INTx.
 */
int pci_alloc_irq_vectors(struct pci_dev *dev, unsigned int min_vecs, unsigned int max_vecs,
                          unsigned int flags)
{
    if (!dev || !dev->bus || !min_vecs || max_vecs < min_vecs)
        return -EINVAL;
    if (dev->msi_enabled || dev->msix_enabled)
        return -EBUSY;
    if (min_vecs > 1)
        return -ENOSPC;
    if (flags & ~PCI_IRQ_ALL_TYPES)
        return -EOPNOTSUPP;
    struct reliefos_driver_pci_device id = {
        .bus = dev->bus->number, .slot = PCI_SLOT(dev->devfn), .function = PCI_FUNC(dev->devfn),
        .vendor_id = dev->vendor, .device_id = dev->device,
    };
    uint32_t irq;
    int ret = -EOPNOTSUPP;
    if (flags & PCI_IRQ_MSIX)
        ret = platform_pci_request_msix(&id, dispatch, dev, &irq);
    bool msix = !ret;
    if (ret && (flags & PCI_IRQ_MSI))
        ret = platform_pci_request_msi(&id, dispatch, dev, &irq);
    if (ret)
        return ret;
    unsigned long state;
    spin_lock_irqsave(&irq_lock, state);
    actions[platform_pci_irq_slot(irq)] = (struct pci_irq_action){
        .pdev = dev, .irq = irq, .owner = dev->driver ? dev->driver->driver.owner : NULL,
    };
    dev->irq = irq;
    dev->msix_enabled = msix;
    dev->msi_enabled = !msix;
    spin_unlock_irqrestore(&irq_lock, state);
    return 1;
}
EXPORT_SYMBOL(pci_alloc_irq_vectors);

/** @brief Translate a zero-based device vector index into a logical IRQ. */
int pci_irq_vector(struct pci_dev *dev, unsigned int nr)
{
    return dev && !nr && dev->irq ? (int)dev->irq : -EINVAL;
}
EXPORT_SYMBOL(pci_irq_vector);

/** @brief Publish one hard handler. Task context, no IRQ threads or shared lines.
 * @return Zero or negative errno. Name and cookie remain borrowed through free_irq.
 */
int request_threaded_irq(unsigned int irq, irq_handler_t handler, irq_handler_t thread_fn,
                         unsigned long flags, const char *name, void *dev)
{
    if ((!handler && !thread_fn) || ((flags & IRQF_SHARED) && !dev))
        return -EINVAL;
    if (thread_fn || (flags & ~(IRQF_NOBALANCING | IRQF_NO_THREAD | IRQF_COND_ONESHOT)))
        return -EOPNOTSUPP;
    unsigned long state;
    spin_lock_irqsave(&irq_lock, state);
    struct pci_irq_action *action = find_action(irq);
    int ret = 0;
    if (!action || action->retiring)
        ret = -EINVAL;
    else if (action->handler || action->draining)
        ret = -EBUSY;
    else {
        action->cookie = dev;
        action->name = name;
        action->handler = handler;
    }
    spin_unlock_irqrestore(&irq_lock, state);
    return ret;
}
EXPORT_SYMBOL(request_threaded_irq);

/** @brief Wait for admitted callbacks. Caller must not hold a handler dependency. */
void synchronize_irq(unsigned int irq)
{
    for (;;) {
        unsigned long state;
        spin_lock_irqsave(&irq_lock, state);
        struct pci_irq_action *action = find_action(irq);
        bool busy = action && action->active;
        spin_unlock_irqrestore(&irq_lock, state);
        if (!busy)
            return;
        __asm__ volatile("pause" ::: "memory");
    }
}
EXPORT_SYMBOL(synchronize_irq);

/** @brief Detach the matching action after the device has masked its source.
 * @return Borrowed IRQ name after all handlers finish, or NULL for no match.
 */
const void *free_irq(unsigned int irq, void *dev_id)
{
    unsigned long state;
    spin_lock_irqsave(&irq_lock, state);
    struct pci_irq_action *action = find_action(irq);
    if (!action || !action->handler || action->cookie != dev_id || action->retiring) {
        spin_unlock_irqrestore(&irq_lock, state);
        return NULL;
    }
    const char *name = action->name;
    action->handler = NULL;
    action->draining = true;
    spin_unlock_irqrestore(&irq_lock, state);
    synchronize_irq(irq);
    spin_lock_irqsave(&irq_lock, state);
    action->cookie = NULL;
    action->name = NULL;
    action->draining = false;
    spin_unlock_irqrestore(&irq_lock, state);
    return name;
}
EXPORT_SYMBOL(free_irq);

/** @brief Disable messages and drain dispatch before discarding the PCI binding.
 * Task context, serialized by the owning driver against requests and teardown.
 */
void pci_free_irq_vectors(struct pci_dev *dev)
{
    if (!dev)
        return;
    unsigned long state;
    spin_lock_irqsave(&irq_lock, state);
    struct pci_irq_action *action = find_action(dev->irq);
    if (!action || action->pdev != dev || action->retiring) {
        spin_unlock_irqrestore(&irq_lock, state);
        return;
    }
    action->retiring = true;
    spin_unlock_irqrestore(&irq_lock, state);
    platform_pci_release_irq(action->irq);
    spin_lock_irqsave(&irq_lock, state);
    *action = (struct pci_irq_action){0};
    dev->irq = 0;
    dev->msi_enabled = dev->msix_enabled = false;
    spin_unlock_irqrestore(&irq_lock, state);
}
EXPORT_SYMBOL(pci_free_irq_vectors);

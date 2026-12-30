/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_IRQDOMAIN_H
#define _LINUX_IRQDOMAIN_H
#include <linux/irq.h>
#include <linux/xarray.h>
#include <linux/mutex.h>

struct fwnode_handle;
struct device;
struct device_node;
struct irq_domain;
struct irq_desc;
struct irq_fwspec {
    struct fwnode_handle *fwnode;
    int param_count;
    u32 param[16];
};

enum irq_domain_bus_token {
    DOMAIN_BUS_ANY, DOMAIN_BUS_WIRED, DOMAIN_BUS_GENERIC_MSI,
    DOMAIN_BUS_PCI_MSI, DOMAIN_BUS_PLATFORM_MSI, DOMAIN_BUS_NEXUS,
    DOMAIN_BUS_IPI, DOMAIN_BUS_FSL_MC_MSI, DOMAIN_BUS_TI_SCI_INTA_MSI,
    DOMAIN_BUS_WAKEUP, DOMAIN_BUS_VMD_MSI, DOMAIN_BUS_PCI_DEVICE_MSI,
    DOMAIN_BUS_PCI_DEVICE_MSIX,
};

struct irq_domain_ops {
    int (*match)(struct irq_domain *, struct device_node *, enum irq_domain_bus_token);
    int (*select)(struct irq_domain *, struct irq_fwspec *, enum irq_domain_bus_token);
    int (*map)(struct irq_domain *, unsigned int, irq_hw_number_t);
    void (*unmap)(struct irq_domain *, unsigned int);
    int (*xlate)(struct irq_domain *, struct device_node *, const u32 *, unsigned int,
                 unsigned long *, unsigned int *);
    int (*alloc)(struct irq_domain *, unsigned int, unsigned int, void *);
    void (*free)(struct irq_domain *, unsigned int, unsigned int);
    int (*activate)(struct irq_domain *, struct irq_data *, bool);
    void (*deactivate)(struct irq_domain *, struct irq_data *);
    int (*translate)(struct irq_domain *, struct irq_fwspec *, unsigned long *, unsigned int *);
};

enum {
    IRQ_DOMAIN_FLAG_HIERARCHY = 1 << 0,
    IRQ_DOMAIN_FLAG_MSI = 1 << 4,
    IRQ_DOMAIN_FLAG_MSI_PARENT = 1 << 8,
    IRQ_DOMAIN_FLAG_MSI_DEVICE = 1 << 9,
};
struct irq_domain {
    struct list_head link;
    const char *name;
    const struct irq_domain_ops *ops;
    void *host_data;
    unsigned int flags, mapcount;
    struct fwnode_handle *fwnode;
    enum irq_domain_bus_token bus_token;
    struct device *dev, *pm_dev;
    struct irq_domain *parent;
    struct mutex mutex;
    struct irq_domain *root;
    irq_hw_number_t hwirq_max;
    unsigned int revmap_size;
    struct xarray revmap_tree;
    struct irq_data *revmap[];
};

static inline void irq_domain_set_pm_device(struct irq_domain *domain, struct device *dev)
{
    if (domain)
        domain->pm_dev = dev;
}
struct irq_domain *__irq_domain_add(struct fwnode_handle *fwnode, unsigned int size,
                                    irq_hw_number_t max, int direct_max,
                                    const struct irq_domain_ops *ops, void *host_data);
static inline struct irq_domain *irq_domain_create_linear(struct fwnode_handle *fwnode,
        unsigned int size, const struct irq_domain_ops *ops, void *data)
{
    return __irq_domain_add(fwnode, size, size, 0, ops, data);
}
static inline struct irq_domain *irq_domain_create_tree(struct fwnode_handle *fwnode,
        const struct irq_domain_ops *ops, void *data)
{
    return __irq_domain_add(fwnode, 0, ~0UL, 0, ops, data);
}
struct irq_domain *irq_domain_create_hierarchy(struct irq_domain *parent,
        unsigned int flags, unsigned int size, struct fwnode_handle *fwnode,
        const struct irq_domain_ops *ops, void *host_data);
static inline bool irq_domain_is_hierarchy(struct irq_domain *domain)
{
    return domain->flags & IRQ_DOMAIN_FLAG_HIERARCHY;
}
static inline bool irq_domain_is_msi(struct irq_domain *domain)
{
    return domain->flags & IRQ_DOMAIN_FLAG_MSI;
}
void irq_domain_remove(struct irq_domain *domain);
int irq_domain_associate(struct irq_domain *domain, unsigned int irq, irq_hw_number_t hwirq);
unsigned int irq_create_mapping_affinity(struct irq_domain *domain, irq_hw_number_t hwirq,
                                          const struct irq_affinity_desc *affinity);
static inline unsigned int irq_create_mapping(struct irq_domain *domain, irq_hw_number_t hwirq)
{
    return irq_create_mapping_affinity(domain, hwirq, NULL);
}
void irq_dispose_mapping(unsigned int irq);
struct irq_desc *__irq_resolve_mapping(struct irq_domain *domain, irq_hw_number_t hwirq,
                                        unsigned int *irq);
static inline struct irq_desc *irq_resolve_mapping(struct irq_domain *domain, irq_hw_number_t hwirq)
{
    return __irq_resolve_mapping(domain, hwirq, NULL);
}
static inline unsigned int irq_find_mapping(struct irq_domain *domain, irq_hw_number_t hwirq)
{
    unsigned int irq = 0;
    __irq_resolve_mapping(domain, hwirq, &irq);
    return irq;
}
struct irq_data *irq_domain_get_irq_data(struct irq_domain *domain, unsigned int irq);
int irq_domain_set_hwirq_and_chip(struct irq_domain *domain, unsigned int irq,
                                  irq_hw_number_t hwirq, const struct irq_chip *chip,
                                  void *chip_data);
void irq_domain_set_info(struct irq_domain *domain, unsigned int irq, irq_hw_number_t hwirq,
                          const struct irq_chip *chip, void *chip_data, irq_flow_handler_t handler,
                          void *handler_data, const char *handler_name);
void irq_domain_reset_irq_data(struct irq_data *d);
int __irq_domain_alloc_irqs(struct irq_domain *domain, int irq_base, unsigned int count,
                            int node, void *arg, bool realloc, const struct irq_affinity_desc *affinity);
static inline int irq_domain_alloc_irqs(struct irq_domain *domain, unsigned int count, int node, void *arg)
{
    return __irq_domain_alloc_irqs(domain, -1, count, node, arg, false, NULL);
}
int irq_domain_alloc_irqs_parent(struct irq_domain *domain, unsigned int base,
                                 unsigned int count, void *arg);
void irq_domain_free_irqs_parent(struct irq_domain *domain, unsigned int base, unsigned int count);
void irq_domain_free_irqs(unsigned int base, unsigned int count);
int irq_domain_activate_irq(struct irq_data *data, bool reserve);
void irq_domain_deactivate_irq(struct irq_data *data);
#endif

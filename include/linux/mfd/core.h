/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MFD_CORE_H
#define MFD_CORE_H
#include <linux/platform_device.h>
#include <linux/property.h>

struct irq_domain;
struct mfd_cell_acpi_match {
    const char *pnpid;
    const unsigned long long adr;
};
struct mfd_cell {
    const char *name;
    int id, level;
    int (*suspend)(struct platform_device *);
    int (*resume)(struct platform_device *);
    void *platform_data;
    size_t pdata_size;
    const struct mfd_cell_acpi_match *acpi_match;
    const struct software_node *swnode;
    const char *of_compatible;
    u64 of_reg;
    bool use_of_reg;
    int num_resources;
    const struct resource *resources;
    bool ignore_resource_conflicts;
    bool pm_runtime_no_callbacks;
    int num_parent_supplies;
    const char *const *parent_supplies;
};
#define MFD_DEP_LEVEL_NORMAL 0
#define MFD_DEP_LEVEL_HIGH 1
static inline const struct mfd_cell *mfd_get_cell(struct platform_device *pdev)
{
    return pdev->mfd_cell;
}
int mfd_add_devices(struct device *parent, int id, const struct mfd_cell *cells, int n_devs,
                    struct resource *mem_base, int irq_base, struct irq_domain *irq_domain);
int devm_mfd_add_devices(struct device *dev, int id, const struct mfd_cell *cells, int n_devs,
                         struct resource *mem_base, int irq_base, struct irq_domain *irq_domain);
static inline int mfd_add_hotplug_devices(struct device *parent, const struct mfd_cell *cells,
                                           int n_devs)
{
    return mfd_add_devices(parent, PLATFORM_DEVID_AUTO, cells, n_devs, NULL, 0, NULL);
}
void mfd_remove_devices(struct device *parent);
void mfd_remove_devices_late(struct device *parent);
#endif

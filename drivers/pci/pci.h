/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRIVERS_PCI_PCI_H
#define DRIVERS_PCI_PCI_H
#include <linux/pci.h>
extern const struct attribute_group *pci_dev_groups[];
extern const struct attribute_group *pci_bus_groups[];
extern const struct class pcibus_class;
int pci_init_devices(void);
void pci_read_bridge_bases(struct pci_bus *bus);
void pci_free_resources(struct pci_dev *dev);
#define PCI_PM_D3HOT_WAIT 10
#define PCI_PM_D3COLD_WAIT 100
struct pci_cap_saved_data {
    u16 cap_nr;
    bool cap_extended;
    unsigned int size;
    u32 data[];
};
struct pci_cap_saved_state {
    struct hlist_node next;
    struct pci_cap_saved_data cap;
};
void pci_allocate_cap_save_buffers(struct pci_dev *dev);
void pci_free_cap_save_buffers(struct pci_dev *dev);
int pci_add_cap_save_buffer(struct pci_dev *dev, char cap, unsigned int size);
int pci_add_ext_cap_save_buffer(struct pci_dev *dev, u16 cap, unsigned int size);
struct pci_cap_saved_state *pci_find_saved_cap(struct pci_dev *dev, char cap);
struct pci_cap_saved_state *pci_find_saved_ext_cap(struct pci_dev *dev, u16 cap);
bool pcie_cap_has_lnkctl(const struct pci_dev *dev);
bool pcie_cap_has_lnkctl2(const struct pci_dev *dev);
bool pcie_cap_has_rtctl(const struct pci_dev *dev);
void pci_init_reset_methods(struct pci_dev *dev);
bool pci_reset_supported(struct pci_dev *dev);
extern struct device_attribute dev_attr_reset_method;
int pci_power_up(struct pci_dev *dev);
void pci_bridge_d3_update(struct pci_dev *dev);
void pci_config_pm_runtime_get(struct pci_dev *dev);
void pci_config_pm_runtime_put(struct pci_dev *dev);
#ifdef CONFIG_ACPI
int pci_dev_acpi_reset(struct pci_dev *dev, bool probe);
bool acpi_pci_power_manageable(struct pci_dev *dev);
int acpi_pci_set_power_state(struct pci_dev *dev, pci_power_t state);
pci_power_t acpi_pci_get_power_state(struct pci_dev *dev);
pci_power_t acpi_pci_choose_state(struct pci_dev *dev);
void acpi_pci_refresh_power_state(struct pci_dev *dev);
#else
static inline bool acpi_pci_power_manageable(struct pci_dev *dev) { (void)dev; return false; }
static inline int acpi_pci_set_power_state(struct pci_dev *dev, pci_power_t state)
{
    (void)dev; (void)state; return -ENODEV;
}
static inline pci_power_t acpi_pci_get_power_state(struct pci_dev *dev)
{
    (void)dev; return PCI_UNKNOWN;
}
static inline pci_power_t acpi_pci_choose_state(struct pci_dev *dev)
{
    (void)dev; return PCI_POWER_ERROR;
}
#endif
void pci_pm_init(struct pci_dev *dev);
void pci_update_current_state(struct pci_dev *dev, pci_power_t state);
bool pci_check_pme_status(struct pci_dev *dev);
int pci_finish_runtime_suspend(struct pci_dev *dev);
void pci_msi_init(struct pci_dev *dev);
#endif

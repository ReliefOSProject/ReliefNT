/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_ACPI_H
#define RELIEFNT_LINUX_ACPI_H
#include <linux/types.h>
#include <acpi/acpi.h>
#define ACPI_GSB_ACCESS_ATTRIB_QUICK 0x02
#define ACPI_GSB_ACCESS_ATTRIB_SEND_RCV 0x04
#define ACPI_GSB_ACCESS_ATTRIB_BYTE 0x06
#define ACPI_GSB_ACCESS_ATTRIB_WORD 0x08
#define ACPI_GSB_ACCESS_ATTRIB_BLOCK 0x0a
#define ACPI_GSB_ACCESS_ATTRIB_MULTIBYTE 0x0b
#define ACPI_GSB_ACCESS_ATTRIB_WORD_CALL 0x0c
#define ACPI_GSB_ACCESS_ATTRIB_BLOCK_CALL 0x0d
#define ACPI_GSB_ACCESS_ATTRIB_RAW_BYTES 0x0e
#define ACPI_GSB_ACCESS_ATTRIB_RAW_PROCESS 0x0f
typedef int (*acpi_tbl_table_handler)(struct acpi_table_header *table);
extern struct kobject *acpi_kobj;
int acpi_table_init(void);
int acpi_table_parse(char *signature, acpi_tbl_table_handler handler);
struct device;
struct pci_dev;
struct pci_bus;
struct kobj_uevent_env;
struct acpi_device;
#if defined(CONFIG_ACPI) && defined(CONFIG_GPIOLIB)
int acpi_dev_gpio_irq_wake_get_by(struct acpi_device *adev, const char *con_id, int index, bool *wake);
#else
#include <linux/errno.h>
static inline int acpi_dev_gpio_irq_wake_get_by(struct acpi_device *adev, const char *con_id,
                                               int index, bool *wake)
{
    (void)adev; (void)con_id; (void)index; (void)wake;
    return -ENXIO;
}
#endif
static inline int acpi_dev_gpio_irq_wake_get(struct acpi_device *adev, int index, bool *wake)
{
    return acpi_dev_gpio_irq_wake_get_by(adev, NULL, index, wake);
}
static inline int acpi_dev_gpio_irq_get_by(struct acpi_device *adev, const char *id, int index)
{
    return acpi_dev_gpio_irq_wake_get_by(adev, id, index, NULL);
}
static inline int acpi_dev_gpio_irq_get(struct acpi_device *adev, int index)
{
    return acpi_dev_gpio_irq_wake_get_by(adev, NULL, index, NULL);
}
#ifdef CONFIG_ACPI
#include <acpi/acpi_bus.h>
#include <linux/resource_ext.h>
static inline void acpi_device_set_enumerated(struct acpi_device *adev) { adev->flags.visited = 1; }
static inline void acpi_device_clear_enumerated(struct acpi_device *adev) { adev->flags.visited = 0; }
int acpi_device_modalias(struct device *dev, char *buf, int size);
int acpi_device_uevent_modalias(const struct device *dev, struct kobj_uevent_env *env);
bool acpi_dev_resource_memory(struct acpi_resource *ares, struct resource *res);
bool acpi_dev_resource_io(struct acpi_resource *ares, struct resource *res);
bool acpi_dev_resource_address_space(struct acpi_resource *ares, struct resource_win *win);
bool acpi_dev_resource_ext_address_space(struct acpi_resource *ares, struct resource_win *win);
unsigned long acpi_dev_irq_flags(u8 trigger, u8 polarity, u8 share, u8 wake);
unsigned int acpi_dev_get_irq_type(int trigger, int polarity);
int acpi_irq_get(acpi_handle handle, unsigned int index, struct resource *res);
bool acpi_dev_resource_interrupt(struct acpi_resource *ares, int index, struct resource *res);
void acpi_dev_free_resource_list(struct list_head *list);
int acpi_dev_get_resources(struct acpi_device *adev, struct list_head *list,
                           int (*preproc)(struct acpi_resource *, void *), void *data);
int acpi_dev_get_memory_resources(struct acpi_device *adev, struct list_head *list);
struct property_entry;
struct platform_device *acpi_create_platform_device(struct acpi_device *adev,
                                                     const struct property_entry *properties);
#define ACPI_COMPANION(dev) to_acpi_device_node(dev_fwnode(dev))
#define ACPI_COMPANION_SET(dev, adev) set_primary_fwnode((dev), acpi_fwnode_handle(adev))
#define ACPI_PTR(ptr) (ptr)
static inline acpi_handle ACPI_HANDLE(const struct device *dev)
{
    struct acpi_device *adev = ACPI_COMPANION(dev);
    return adev ? adev->handle : NULL;
}
int acpi_pci_irq_enable(struct pci_dev *dev);
void acpi_pci_irq_disable(struct pci_dev *dev);
void acpi_pci_add_bus(struct pci_bus *bus);
void acpi_pci_remove_bus(struct pci_bus *bus);
#else
#include <linux/errno.h>
static inline int acpi_device_modalias(struct device *dev, char *buf, int size)
{
    (void)dev; (void)buf; (void)size;
    return -ENODEV;
}
static inline int acpi_device_uevent_modalias(const struct device *dev, struct kobj_uevent_env *env)
{
    (void)dev; (void)env;
    return -ENODEV;
}
#define ACPI_PTR(ptr) NULL
#define ACPI_COMPANION(dev) NULL
#define ACPI_COMPANION_SET(dev, adev) do {} while (0)
#define ACPI_HANDLE(dev) NULL
static inline int acpi_pci_irq_enable(struct pci_dev *dev) { (void)dev; return 0; }
static inline void acpi_pci_irq_disable(struct pci_dev *dev) { (void)dev; }
static inline void acpi_pci_add_bus(struct pci_bus *bus) { (void)bus; }
static inline void acpi_pci_remove_bus(struct pci_bus *bus) { (void)bus; }
#endif
enum acpi_irq_model_id {
    ACPI_IRQ_MODEL_PIC, ACPI_IRQ_MODEL_IOAPIC, ACPI_IRQ_MODEL_IOSAPIC, ACPI_IRQ_MODEL_PLATFORM,
    ACPI_IRQ_MODEL_GIC, ACPI_IRQ_MODEL_LPIC, ACPI_IRQ_MODEL_RINTC, ACPI_IRQ_MODEL_COUNT,
};
extern enum acpi_irq_model_id acpi_irq_model;
int acpi_gsi_to_irq(u32 gsi, unsigned int *irq);
int acpi_isa_irq_to_gsi(unsigned int isa_irq, u32 *gsi);
int acpi_register_gsi(struct device *dev, u32 gsi, int triggering, int polarity);
void acpi_unregister_gsi(u32 gsi);
#endif

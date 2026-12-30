/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LINUX_MSI_H
#define LINUX_MSI_H
#include <linux/msi_api.h>
#include <linux/device.h>
#include <linux/irqdomain.h>

struct msi_msg { u32 address_lo, address_hi, data; };
struct pci_msi_desc {
    union { u32 msi_mask; u32 msix_ctrl; };
    struct {
        u8 is_msix:1, multiple:3, multi_cap:3, can_mask:1;
        u8 is_64:1, is_virtual:1;
        unsigned int default_irq;
    } msi_attrib;
    union { u8 mask_pos; void __iomem *mask_base; };
};
union msi_domain_cookie { u64 value; void *ptr; };
struct msi_desc_data {
    union msi_domain_cookie dcookie;
    union msi_instance_cookie icookie;
};
struct msi_desc {
    unsigned int irq, nvec_used;
    struct device *dev;
    struct msi_msg msg;
    struct irq_affinity_desc *affinity;
    const void *iommu_cookie;
    struct device_attribute *sysfs_attrs;
    void (*write_msi_msg)(struct msi_desc *, void *);
    void *write_msi_msg_data;
    u16 msi_index;
    union { struct pci_msi_desc pci; struct msi_desc_data data; };
};
#define MSI_MAX_INDEX 65535U
enum msi_desc_filter { MSI_DESC_ALL, MSI_DESC_NOTASSOCIATED, MSI_DESC_ASSOCIATED };
static inline struct device *msi_desc_to_dev(struct msi_desc *desc) { return desc->dev; }
void get_cached_msi_msg(unsigned int irq, struct msi_msg *msg);
struct msi_dev_domain {
    struct xarray store;
    struct irq_domain *domain;
};
int msi_setup_device_data(struct device *dev);
void msi_lock_descs(struct device *dev);
void msi_unlock_descs(struct device *dev);
struct msi_desc *msi_domain_first_desc(struct device *dev, unsigned int domid, enum msi_desc_filter filter);
struct msi_desc *msi_next_desc(struct device *dev, unsigned int domid, enum msi_desc_filter filter);
static inline struct msi_desc *msi_first_desc(struct device *dev, enum msi_desc_filter filter)
{
    return msi_domain_first_desc(dev, MSI_DEFAULT_DOMAIN, filter);
}
#define msi_domain_for_each_desc(desc, dev, domid, filter) \
    for ((desc) = msi_domain_first_desc(dev, domid, filter); (desc); \
         (desc) = msi_next_desc(dev, domid, filter))
#define msi_for_each_desc(desc, dev, filter) \
    msi_domain_for_each_desc(desc, dev, MSI_DEFAULT_DOMAIN, filter)
int msi_domain_insert_msi_desc(struct device *dev, unsigned int domid, struct msi_desc *init);
static inline int msi_insert_msi_desc(struct device *dev, struct msi_desc *init)
{
    return msi_domain_insert_msi_desc(dev, MSI_DEFAULT_DOMAIN, init);
}
void msi_domain_free_msi_descs_range(struct device *dev, unsigned int domid,
                                     unsigned int first, unsigned int last);
static inline void msi_free_msi_descs_range(struct device *dev, unsigned int first, unsigned int last)
{
    msi_domain_free_msi_descs_range(dev, MSI_DEFAULT_DOMAIN, first, last);
}
static inline void msi_free_msi_descs(struct device *dev)
{
    msi_free_msi_descs_range(dev, 0, MSI_MAX_INDEX);
}
#include <asm/msi.h>

struct msi_domain_info;
struct msi_domain_ops {
    irq_hw_number_t (*get_hwirq)(struct msi_domain_info *, msi_alloc_info_t *);
    int (*msi_init)(struct irq_domain *, struct msi_domain_info *, unsigned int,
                    irq_hw_number_t, msi_alloc_info_t *);
    void (*msi_free)(struct irq_domain *, struct msi_domain_info *, unsigned int);
    int (*msi_prepare)(struct irq_domain *, struct device *, int, msi_alloc_info_t *);
    void (*prepare_desc)(struct irq_domain *, msi_alloc_info_t *, struct msi_desc *);
    void (*set_desc)(msi_alloc_info_t *, struct msi_desc *);
    int (*domain_alloc_irqs)(struct irq_domain *, struct device *, int);
    void (*domain_free_irqs)(struct irq_domain *, struct device *);
    void (*msi_post_free)(struct irq_domain *, struct device *);
};
struct msi_domain_info {
    u32 flags;
    enum irq_domain_bus_token bus_token;
    unsigned int hwsize;
    struct msi_domain_ops *ops;
    struct irq_chip *chip;
    void *chip_data;
    irq_flow_handler_t handler;
    void *handler_data;
    const char *handler_name;
    void *data;
};
struct msi_domain_template {
    char name[48];
    struct irq_chip chip;
    struct msi_domain_ops ops;
    struct msi_domain_info info;
};
enum {
    MSI_FLAG_USE_DEF_DOM_OPS = 1U << 0,
    MSI_FLAG_USE_DEF_CHIP_OPS = 1U << 1,
    MSI_FLAG_ACTIVATE_EARLY = 1U << 2,
    MSI_FLAG_MUST_REACTIVATE = 1U << 3,
    MSI_FLAG_DEV_SYSFS = 1U << 4,
    MSI_FLAG_ALLOC_SIMPLE_MSI_DESCS = 1U << 5,
    MSI_FLAG_FREE_MSI_DESCS = 1U << 6,
    MSI_FLAG_USE_DEV_FWNODE = 1U << 7,
    MSI_FLAG_PARENT_PM_DEV = 1U << 8,
    MSI_FLAG_PCI_MSI_MASK_PARENT = 1U << 9,
    MSI_FLAG_MULTI_PCI_MSI = 1U << 16,
    MSI_FLAG_PCI_MSIX = 1U << 17,
    MSI_FLAG_LEVEL_CAPABLE = 1U << 18,
    MSI_FLAG_MSIX_CONTIGUOUS = 1U << 19,
    MSI_FLAG_PCI_MSIX_ALLOC_DYN = 1U << 20,
    MSI_FLAG_NO_AFFINITY = 1U << 21,
};
static inline struct msi_domain_info *msi_get_domain_info(struct irq_domain *domain)
{
    return domain->host_data;
}
struct irq_domain *msi_get_device_domain(struct device *dev, unsigned int domid);
bool msi_create_device_irq_domain(struct device *dev, unsigned int domid,
                                  const struct msi_domain_template *template,
                                  unsigned int hwsize, void *domain_data, void *chip_data);
void msi_remove_device_irq_domain(struct device *dev, unsigned int domid);
bool msi_match_device_irq_domain(struct device *dev, unsigned int domid,
                                 enum irq_domain_bus_token token);
int msi_domain_alloc_irqs_range_locked(struct device *dev, unsigned int domid,
                                        unsigned int first, unsigned int last);
int msi_domain_alloc_irqs_range(struct device *dev, unsigned int domid,
                                unsigned int first, unsigned int last);
int msi_domain_alloc_irqs_all_locked(struct device *dev, unsigned int domid, int nirqs);
void msi_domain_free_irqs_range_locked(struct device *dev, unsigned int domid,
                                        unsigned int first, unsigned int last);
void msi_domain_free_irqs_range(struct device *dev, unsigned int domid,
                                unsigned int first, unsigned int last);
void msi_domain_free_irqs_all_locked(struct device *dev, unsigned int domid);
void msi_domain_free_irqs_all(struct device *dev, unsigned int domid);
struct pci_dev;
void pci_msi_mask_irq(struct irq_data *data);
void pci_msi_unmask_irq(struct irq_data *data);
void pci_write_msi_msg(unsigned int irq, struct msi_msg *msg);
void __pci_write_msi_msg(struct msi_desc *entry, struct msi_msg *msg);
void __pci_read_msi_msg(struct msi_desc *entry, struct msi_msg *msg);
struct irq_domain *pci_msi_get_device_domain(struct pci_dev *pdev);
#endif

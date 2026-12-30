/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LINUX_PCI_H
#define LINUX_PCI_H
#include <linux/device.h>
#include <linux/ioport.h>
#include <linux/resource_ext.h>
#include <linux/io.h>
#include <linux/err.h>
#include <linux/atomic.h>
#include <linux/uuid.h>
#include <linux/module.h>
#include <linux/errno.h>
#include <linux/pci_regs.h>
#include <linux/pci_ids.h>
#include <linux/interrupt.h>
#include <linux/msi_api.h>
#include <linux/spinlock.h>
#include <linux/bits.h>
#include <linux/list.h>
#include <linux/rwsem.h>
#ifndef __KERNEL__
typedef unsigned long kernel_ulong_t;
#endif
#include <linux/mod_devicetable.h>

#define PCI_DEVFN(slot, func) ((((slot) & 0x1fu) << 3) | ((func) & 7u))
#define PCI_SLOT(devfn) (((devfn) >> 3) & 0x1f)
#define PCI_FUNC(devfn) ((devfn) & 7)
#define PCI_IRQ_INTX       (1 << 0)
#define PCI_IRQ_MSI        (1 << 1)
#define PCI_IRQ_MSIX       (1 << 2)
#define PCI_IRQ_AFFINITY   (1 << 3)
#define PCI_IRQ_VIRTUAL    (1 << 4)
#define PCI_IRQ_ALL_TYPES  (PCI_IRQ_INTX | PCI_IRQ_MSI | PCI_IRQ_MSIX)
#define PCI_DEVICE(vend, dev) .vendor = (vend), .device = (dev), \
    .subvendor = PCI_ANY_ID, .subdevice = PCI_ANY_ID
#define PCI_DEVICE_SUB(vend, dev, subvend, subdev) .vendor = (vend), .device = (dev), \
    .subvendor = (subvend), .subdevice = (subdev)
#define PCI_DEVICE_CLASS(cls, mask) PCI_DEVICE(PCI_ANY_ID, PCI_ANY_ID), \
    .class = (cls), .class_mask = (mask)

#define PCIBIOS_SUCCESSFUL           0x00
#define PCIBIOS_FUNC_NOT_SUPPORTED   0x81
#define PCIBIOS_BAD_VENDOR_ID        0x83
#define PCIBIOS_DEVICE_NOT_FOUND     0x86
#define PCIBIOS_BAD_REGISTER_NUMBER  0x87
#define PCIBIOS_SET_FAILED           0x88
#define PCIBIOS_BUFFER_TOO_SMALL     0x89

static inline int pcibios_err_to_errno(int status)
{
    if (status <= 0)
        return status;
    switch (status) {
    case PCIBIOS_FUNC_NOT_SUPPORTED: return -ENOENT;
    case PCIBIOS_BAD_VENDOR_ID: return -ENOTTY;
    case PCIBIOS_DEVICE_NOT_FOUND: return -ENODEV;
    case PCIBIOS_BAD_REGISTER_NUMBER: return -EFAULT;
    case PCIBIOS_SET_FAILED: return -EIO;
    case PCIBIOS_BUFFER_TOO_SMALL: return -ENOSPC;
    default: return -ERANGE;
    }
}

enum {
    PCI_STD_RESOURCES = 0, PCI_STD_RESOURCE_END = PCI_STD_NUM_BARS - 1,
    PCI_ROM_RESOURCE, PCI_BRIDGE_RESOURCES,
    PCI_BRIDGE_RESOURCE_END = PCI_BRIDGE_RESOURCES + 3,
    PCI_BRIDGE_RESOURCE_NUM = PCI_BRIDGE_RESOURCE_END - PCI_BRIDGE_RESOURCES + 1,
    PCI_NUM_RESOURCES = PCI_BRIDGE_RESOURCE_END + 1, DEVICE_COUNT_RESOURCE = PCI_NUM_RESOURCES,
};

typedef unsigned int pci_channel_state_t;
enum pci_channel_state {
    pci_channel_io_normal = 1,
    pci_channel_io_frozen,
    pci_channel_io_perm_failure,
};

typedef int pci_power_t;
#define PCI_D0 0
#define PCI_D1 1
#define PCI_D2 2
#define PCI_D3hot 3
#define PCI_D3cold 4
#define PCI_UNKNOWN 5
#define PCI_POWER_ERROR (-1)
extern const char *pci_power_names[];
static inline const char *pci_power_name(pci_power_t state)
{
    return pci_power_names[state + 1];
}
typedef unsigned int pci_dev_flags_t;
enum pci_dev_flags {
    PCI_DEV_FLAGS_MSI_INTX_DISABLE_BUG = 1U << 0,
    PCI_DEV_FLAGS_NO_D3 = 1U << 1,
    PCI_DEV_FLAGS_ASSIGNED = 1U << 2,
    PCI_DEV_FLAGS_ACS_ENABLED_QUIRK = 1U << 3,
    PCI_DEV_FLAG_PCIE_BRIDGE_ALIAS = 1U << 5,
    PCI_DEV_FLAGS_NO_BUS_RESET = 1U << 6,
    PCI_DEV_FLAGS_NO_PM_RESET = 1U << 7,
    PCI_DEV_FLAGS_VPD_REF_F0 = 1U << 8,
    PCI_DEV_FLAGS_BRIDGE_XLATE_ROOT = 1U << 9,
    PCI_DEV_FLAGS_NO_FLR_RESET = 1U << 10,
    PCI_DEV_FLAGS_NO_RELAXED_ORDERING = 1U << 11,
    PCI_DEV_FLAGS_HAS_MSI_MASKING = 1U << 12,
};
struct pci_saved_state;
#define PCI_NUM_RESET_METHODS 8
#define PCI_RESET_PROBE true
#define PCI_RESET_DO_RESET false

struct pci_bus;
struct pci_ops {
    int (*add_bus)(struct pci_bus *bus);
    void (*remove_bus)(struct pci_bus *bus);
    void __iomem *(*map_bus)(struct pci_bus *bus, unsigned int devfn, int where);
    int (*read)(struct pci_bus *bus, unsigned int devfn, int where, int size, u32 *value);
    int (*write)(struct pci_bus *bus, unsigned int devfn, int where, int size, u32 value);
};

int pci_generic_config_read(struct pci_bus *bus, unsigned int devfn, int where, int size, u32 *val);
int pci_generic_config_write(struct pci_bus *bus, unsigned int devfn, int where, int size, u32 val);
int pci_generic_config_read32(struct pci_bus *bus, unsigned int devfn, int where, int size, u32 *val);
int pci_generic_config_write32(struct pci_bus *bus, unsigned int devfn, int where, int size, u32 val);
struct pci_bus_resource {
    struct list_head list;
    struct resource *res;
    unsigned int flags;
};
struct pci_host_bridge {
    struct device dev;
    struct pci_bus *bus;
    struct pci_ops *ops, *child_ops;
    void *sysdata;
    int busnr, domain_nr;
    struct list_head windows, dma_ranges;
    void (*release_fn)(struct pci_host_bridge *);
    void *release_data;
    unsigned int preserve_config:1;
    unsigned long private[] __attribute__((aligned(8)));
};

struct pci_bus {
    struct list_head node;
    struct pci_bus *parent;
    struct list_head children, devices, slots;
    struct pci_dev *self;
    struct device *bridge;
    struct pci_ops *ops;
    struct resource *resource[PCI_BRIDGE_RESOURCE_NUM];
    struct list_head resources;
    struct resource busn_res;
    void *sysdata;
    u8 number, primary;
    int domain_nr;
    char name[48];
    struct device dev;
    bool is_added;
};

struct pci_dev {
    struct list_head bus_list;
    struct pci_bus *bus, *subordinate;
    unsigned int devfn;
    uint16_t vendor, device, subsystem_vendor, subsystem_device;
    unsigned int class;
    uint8_t revision, hdr_type;
    u8 pcie_cap, pin;
    u16 pcie_flags_reg;
    u32 devcap;
    bool block_cfg_access;
    u8 reset_methods[PCI_NUM_RESET_METHODS];
    int cfg_size;
    bool multifunction, match_driver, is_added;
    const char *driver_override;
    pci_dev_flags_t dev_flags;
    pci_power_t current_state;
    u8 pm_cap;
    unsigned int pme_support:5, pme_poll:1, pinned:1, config_rrs_sv:1, imm_ready:1;
    unsigned int d1_support:1, d2_support:1, no_d1d2:1, no_d3cold:1, bridge_d3:1;
    unsigned int d3cold_allowed:1, wakeup_prepared:1, skip_bus_pm:1, state_saved:1;
    unsigned int d3hot_delay, d3cold_delay;
    spinlock_t pcie_cap_lock;
    u32 saved_config_space[16];
    struct hlist_head saved_cap_space;
    pci_channel_state_t error_state;
    struct resource resource[PCI_NUM_RESOURCES];
    int rom_base_reg;
    bool mmio_always_on;
    uint64_t dma_mask;
    struct device_dma_parameters dma_parms;
    atomic_t enable_cnt;
    bool is_busmaster;
    unsigned int irq;
    bool msi_enabled, msix_enabled, irq_managed, ari_enabled;
    bool no_msi, broken_intx_masking, msi_devres;
    u8 msi_cap, msix_cap;
    raw_spinlock_t msi_lock;
    void __iomem *msix_base;
    struct pci_driver *driver;
    struct device dev;

};

struct pci_dynids {
    spinlock_t lock;
    struct list_head list;
};
typedef unsigned int pci_ers_result_t;
enum pci_ers_result {
    PCI_ERS_RESULT_NONE = 1,
    PCI_ERS_RESULT_CAN_RECOVER,
    PCI_ERS_RESULT_NEED_RESET,
    PCI_ERS_RESULT_DISCONNECT,
    PCI_ERS_RESULT_RECOVERED,
    PCI_ERS_RESULT_NO_AER_DRIVER,
};

struct pci_error_handlers {
    pci_ers_result_t (*error_detected)(struct pci_dev *, pci_channel_state_t);
    pci_ers_result_t (*mmio_enabled)(struct pci_dev *);
    pci_ers_result_t (*slot_reset)(struct pci_dev *);
    void (*reset_prepare)(struct pci_dev *);
    void (*reset_done)(struct pci_dev *);
    void (*resume)(struct pci_dev *);
    void (*cor_error_detected)(struct pci_dev *);
};

struct pci_driver {
    const char *name;
    const struct pci_device_id *id_table;
    int (*probe)(struct pci_dev *pdev, const struct pci_device_id *id);
    void (*remove)(struct pci_dev *pdev);
    int (*suspend)(struct pci_dev *pdev, pm_message_t state);
    int (*resume)(struct pci_dev *pdev);
    void (*shutdown)(struct pci_dev *pdev);
    const struct pci_error_handlers *err_handler;
    const struct attribute_group **groups, **dev_groups;
    struct device_driver driver;
    struct pci_dynids dynids;
};

/** @brief Exclude userspace configuration access across a function reset. */
void pci_cfg_access_lock(struct pci_dev *dev);
bool pci_cfg_access_trylock(struct pci_dev *dev);
void pci_cfg_access_unlock(struct pci_dev *dev);
void pci_dev_lock(struct pci_dev *dev);
int pci_dev_trylock(struct pci_dev *dev);
void pci_dev_unlock(struct pci_dev *dev);
int pci_user_read_config_byte(struct pci_dev *dev, int where, u8 *val);
int pci_user_read_config_word(struct pci_dev *dev, int where, u16 *val);
int pci_user_read_config_dword(struct pci_dev *dev, int where, u32 *val);
int pci_user_write_config_byte(struct pci_dev *dev, int where, u8 val);
int pci_user_write_config_word(struct pci_dev *dev, int where, u16 val);
int pci_user_write_config_dword(struct pci_dev *dev, int where, u32 val);
int pci_bus_read_config_byte(struct pci_bus *bus, unsigned int devfn, int where, u8 *value);
int pci_bus_write_config_byte(struct pci_bus *bus, unsigned int devfn, int where, u8 value);
int pci_bus_read_config_word(struct pci_bus *bus, unsigned int devfn, int where, u16 *value);
int pci_bus_write_config_word(struct pci_bus *bus, unsigned int devfn, int where, u16 value);
int pci_bus_read_config_dword(struct pci_bus *bus, unsigned int devfn, int where, u32 *value);
int pci_bus_write_config_dword(struct pci_bus *bus, unsigned int devfn, int where, u32 value);
int pci_read_config_byte(const struct pci_dev *dev, int where, u8 *value);
int pci_read_config_word(const struct pci_dev *dev, int where, u16 *value);
int pci_read_config_dword(const struct pci_dev *dev, int where, u32 *value);
int pci_write_config_byte(const struct pci_dev *dev, int where, u8 value);
int pci_write_config_word(const struct pci_dev *dev, int where, u16 value);
int pci_write_config_dword(const struct pci_dev *dev, int where, u32 value);
#define pci_resource_n(dev, bar) (&(dev)->resource[(bar)])
#define pci_resource_start(dev, bar) (pci_resource_n(dev, bar)->start)
#define pci_resource_end(dev, bar) (pci_resource_n(dev, bar)->end)
#define pci_resource_flags(dev, bar) (pci_resource_n(dev, bar)->flags)
static inline resource_size_t pci_resource_len(struct pci_dev *dev, int bar)
{
    const struct resource *res = pci_resource_n(dev, bar);
    return res->end ? resource_size(res) : 0;
}
void pci_add_resource_offset(struct list_head *resources, struct resource *res, resource_size_t offset);
void pci_add_resource(struct list_head *resources, struct resource *res);
void pci_free_resource_list(struct list_head *resources);
#define pci_bus_for_each_resource(bus, res) \
    for (int __b = 0; ((res) = pci_bus_resource_n((bus), __b)) || __b < PCI_BRIDGE_RESOURCE_NUM; ++__b)
resource_size_t pcibios_align_resource(void *data, const struct resource *res,
                                        resource_size_t size, resource_size_t align);
int pci_bus_alloc_resource(struct pci_bus *bus, struct resource *res, resource_size_t size,
                           resource_size_t align, resource_size_t min, unsigned long type_mask,
                           resource_alignf alignf, void *data);
void pci_bus_claim_resources(struct pci_bus *bus);
void pci_bus_add_resource(struct pci_bus *bus, struct resource *res, unsigned int flags);
struct resource *pci_bus_resource_n(const struct pci_bus *bus, int n);
struct resource *pci_find_parent_resource(const struct pci_dev *dev, struct resource *res);
int pci_claim_resource(struct pci_dev *dev, int resno);
void pci_update_resource(struct pci_dev *dev, int resno);
int pci_assign_resource(struct pci_dev *pdev, int bar);
void pci_release_resource(struct pci_dev *pdev, int bar);
int pci_select_bars(struct pci_dev *pdev, unsigned long flags);
int pci_request_region(struct pci_dev *pdev, int bar, const char *name);
void pci_release_region(struct pci_dev *pdev, int bar);
int pci_request_selected_regions(struct pci_dev *pdev, int bars, const char *name);
void pci_release_selected_regions(struct pci_dev *pdev, int bars);
int pci_request_regions(struct pci_dev *pdev, const char *name);
void pci_release_regions(struct pci_dev *pdev);
void __iomem *pci_iomap_range(struct pci_dev *pdev, int bar, unsigned long offset, unsigned long maxlen);
void __iomem *pci_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen);
void pci_iounmap(struct pci_dev *pdev, void __iomem *addr);
int pcim_enable_device(struct pci_dev *pdev);
int pcim_request_region(struct pci_dev *pdev, int bar, const char *name);
void pcim_release_region(struct pci_dev *pdev, int bar);
void __iomem *pcim_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen);
void __iomem *pcim_iomap_region(struct pci_dev *pdev, int bar, const char *name);
void __iomem *pcim_iomap_range(struct pci_dev *pdev, int bar, unsigned long offset, unsigned long len);
void pcim_iounmap(struct pci_dev *pdev, void __iomem *addr);
int pci_cfg_space_size(struct pci_dev *dev);
u16 pci_find_ext_capability(struct pci_dev *dev, int cap);
u16 pci_find_next_ext_capability(struct pci_dev *dev, u16 pos, int cap);
u16 pci_find_vsec_capability(struct pci_dev *dev, u16 vendor, int cap);
u16 pci_find_dvsec_capability(struct pci_dev *dev, u16 vendor, u16 dvsec);
u64 pci_get_dsn(struct pci_dev *dev);
u8 pci_find_capability(struct pci_dev *dev, int cap);
u8 pci_find_next_capability(struct pci_dev *dev, u8 pos, int cap);
/** @brief Snapshot/restore standard config and supported capabilities around power loss. */
int pci_save_state(struct pci_dev *dev);
void pci_restore_state(struct pci_dev *dev);
struct pci_saved_state *pci_store_saved_state(struct pci_dev *dev);
int pci_load_saved_state(struct pci_dev *dev, struct pci_saved_state *state);
int pci_load_and_free_saved_state(struct pci_dev *dev, struct pci_saved_state **state);
int pci_platform_power_transition(struct pci_dev *dev, pci_power_t state);
int pci_set_power_state(struct pci_dev *dev, pci_power_t state);
int pci_set_power_state_locked(struct pci_dev *dev, pci_power_t state);
pci_power_t pci_choose_state(struct pci_dev *dev, pm_message_t state);
bool pci_pme_capable(struct pci_dev *dev, pci_power_t state);
void pci_pme_active(struct pci_dev *dev, bool enable);
int pci_enable_wake(struct pci_dev *dev, pci_power_t state, bool enable);
int pci_wake_from_d3(struct pci_dev *dev, bool enable);
int pci_prepare_to_sleep(struct pci_dev *dev);
int pci_back_from_sleep(struct pci_dev *dev);
bool pci_dev_run_wake(struct pci_dev *dev);
void pci_d3cold_enable(struct pci_dev *dev);
void pci_d3cold_disable(struct pci_dev *dev);
void pci_resume_bus(struct pci_bus *bus);
void pci_bus_set_current_state(struct pci_bus *bus, pci_power_t state);
bool pcie_relaxed_ordering_enabled(struct pci_dev *dev);
int pci_enable_device(struct pci_dev *dev);
int pci_enable_device_mem(struct pci_dev *dev);
void pci_disable_device(struct pci_dev *dev);
void pci_set_master(struct pci_dev *dev);
void pci_clear_master(struct pci_dev *dev);
static inline int pci_channel_offline(struct pci_dev *dev)
{
    return dev->error_state != pci_channel_io_normal;
}
static inline bool pci_dev_is_disconnected(const struct pci_dev *dev)
{
    return __atomic_load_n(&dev->error_state, __ATOMIC_RELAXED) == pci_channel_io_perm_failure;
}
static inline int pci_pcie_cap(const struct pci_dev *dev) { return dev->pcie_cap; }
static inline bool pci_is_pcie(const struct pci_dev *dev) { return pci_pcie_cap(dev) != 0; }
int pci_wait_for_pending(struct pci_dev *dev, int pos, u16 mask);
int pcie_flr(struct pci_dev *dev);
int pcie_reset_flr(struct pci_dev *dev, bool probe);
int __pci_reset_function_locked(struct pci_dev *dev);
int pci_reset_function_locked(struct pci_dev *dev);
int pci_reset_function(struct pci_dev *dev);
int pci_try_reset_function(struct pci_dev *dev);
void pci_reset_secondary_bus(struct pci_dev *dev);
int pci_bridge_secondary_bus_reset(struct pci_dev *dev);
int pci_probe_reset_bus(struct pci_bus *bus);
int pci_reset_bus(struct pci_dev *dev);
int pci_wait_for_pending_transaction(struct pci_dev *dev);
u8 pci_swizzle_interrupt_pin(const struct pci_dev *dev, u8 pin);
int pci_get_interrupt_pin(struct pci_dev *dev, struct pci_dev **bridge);
u8 pci_common_swizzle(struct pci_dev *dev, u8 *pin);
void pci_intx(struct pci_dev *dev, int enable);
bool pci_check_and_mask_intx(struct pci_dev *dev);
bool pci_check_and_unmask_intx(struct pci_dev *dev);
int pci_request_irq(struct pci_dev *dev, unsigned int nr, irq_handler_t handler,
                    irq_handler_t thread_fn, void *dev_id, const char *fmt, ...)
                    __attribute__((format(printf, 6, 7)));
void pci_free_irq(struct pci_dev *dev, unsigned int nr, void *dev_id);
struct msix_entry { u32 vector; u16 entry; };
static inline bool pci_dev_msi_enabled(struct pci_dev *dev)
{
    return dev->msi_enabled || dev->msix_enabled;
}
int pci_msi_vec_count(struct pci_dev *dev);
int pci_msix_vec_count(struct pci_dev *dev);
int pci_msi_enabled(void);
int pci_enable_msi(struct pci_dev *dev);
int pci_enable_msix_range(struct pci_dev *dev, struct msix_entry *entries, int minvec, int maxvec);
static inline int pci_enable_msix_exact(struct pci_dev *dev, struct msix_entry *entries, int nvec)
{
    int rc = pci_enable_msix_range(dev, entries, nvec, nvec);
    return rc < 0 ? rc : 0;
}
void pci_disable_msi(struct pci_dev *dev);
void pci_disable_msix(struct pci_dev *dev);
void pci_restore_msi_state(struct pci_dev *dev);
bool pci_msix_can_alloc_dyn(struct pci_dev *dev);
struct msi_map pci_msix_alloc_irq_at(struct pci_dev *dev, unsigned int index,
                                     const struct irq_affinity_desc *affdesc);
void pci_msix_free_irq(struct pci_dev *dev, struct msi_map map);
const struct cpumask *pci_irq_get_affinity(struct pci_dev *dev, int vec);
int pci_alloc_irq_vectors_affinity(struct pci_dev *dev, unsigned int min_vecs,
                                   unsigned int max_vecs, unsigned int flags,
                                   struct irq_affinity *affd);
int pci_alloc_irq_vectors(struct pci_dev *dev, unsigned int min_vecs, unsigned int max_vecs,
                          unsigned int flags);
void pci_free_irq_vectors(struct pci_dev *dev);
int pci_irq_vector(struct pci_dev *dev, unsigned int nr);
static inline int pci_is_enabled(struct pci_dev *dev) { return atomic_read(&dev->enable_cnt) > 0; }

extern const struct bus_type pci_bus_type;
static inline bool dev_is_pci(const struct device *dev) { return dev->bus == &pci_bus_type; }
#define to_pci_dev(ptr) ((struct pci_dev *)((char *)(ptr) - offsetof(struct pci_dev, dev)))
#define to_pci_driver(ptr) ((struct pci_driver *)((char *)(ptr) - offsetof(struct pci_driver, driver)))

static inline const char *pci_name(const struct pci_dev *pdev) { return dev_name(&pdev->dev); }
static inline void *pci_get_drvdata(struct pci_dev *pdev) { return dev_get_drvdata(&pdev->dev); }
static inline void pci_set_drvdata(struct pci_dev *pdev, void *data) { dev_set_drvdata(&pdev->dev, data); }
static inline struct pci_dev *pci_dev_get(struct pci_dev *pdev)
{
    return pdev && get_device(&pdev->dev) ? pdev : NULL;
}
static inline void pci_dev_put(struct pci_dev *pdev)
{
    if (pdev)
        put_device(&pdev->dev);
}

extern struct list_head pci_root_buses;
extern struct rw_semaphore pci_bus_sem;
#define to_pci_host_bridge(d) container_of(d, struct pci_host_bridge, dev)
#define to_pci_bus(d) container_of(d, struct pci_bus, dev)
static inline int pci_domain_nr(const struct pci_bus *bus) { return bus->domain_nr; }
static inline bool pci_ari_enabled(struct pci_bus *bus)
{
    return bus->self && bus->self->ari_enabled;
}
static inline bool pci_is_root_bus(struct pci_bus *bus) { return !bus->parent; }
static inline bool pci_is_bridge(struct pci_dev *dev)
{
    return dev->hdr_type == PCI_HEADER_TYPE_BRIDGE || dev->hdr_type == PCI_HEADER_TYPE_CARDBUS;
}
static inline struct pci_dev *pci_upstream_bridge(struct pci_dev *dev) { return dev->bus->self; }
static inline int pci_pcie_type(const struct pci_dev *dev)
{
    return (dev->pcie_flags_reg & PCI_EXP_FLAGS_TYPE) >> 4;
}
static inline u16 pcie_caps_reg(const struct pci_dev *dev) { return dev->pcie_flags_reg; }
static inline int pcie_cap_version(const struct pci_dev *dev)
{
    return pcie_caps_reg(dev) & PCI_EXP_FLAGS_VERS;
}
static inline bool pcie_downstream_port(const struct pci_dev *dev)
{
    int type = pci_pcie_type(dev);
    return type == PCI_EXP_TYPE_ROOT_PORT || type == PCI_EXP_TYPE_DOWNSTREAM ||
           type == PCI_EXP_TYPE_PCIE_BRIDGE;
}
int pcie_capability_read_word(struct pci_dev *dev, int pos, u16 *val);
int pcie_capability_read_dword(struct pci_dev *dev, int pos, u32 *val);
int pcie_capability_write_word(struct pci_dev *dev, int pos, u16 val);
int pcie_capability_write_dword(struct pci_dev *dev, int pos, u32 val);
int pcie_capability_clear_and_set_word_locked(struct pci_dev *dev, int pos, u16 clear, u16 set);
int pcie_capability_clear_and_set_word_unlocked(struct pci_dev *dev, int pos, u16 clear, u16 set);
int pcie_capability_clear_and_set_dword(struct pci_dev *dev, int pos, u32 clear, u32 set);
static inline int pcie_capability_clear_and_set_word(struct pci_dev *dev, int pos, u16 clear, u16 set)
{
    if (pos == PCI_EXP_LNKCTL || pos == PCI_EXP_RTCTL)
        return pcie_capability_clear_and_set_word_locked(dev, pos, clear, set);
    return pcie_capability_clear_and_set_word_unlocked(dev, pos, clear, set);
}
static inline int pcie_capability_set_word(struct pci_dev *dev, int pos, u16 bits)
{
    return pcie_capability_clear_and_set_word(dev, pos, 0, bits);
}
static inline int pcie_capability_clear_word(struct pci_dev *dev, int pos, u16 bits)
{
    return pcie_capability_clear_and_set_word(dev, pos, bits, 0);
}
static inline int pcie_capability_set_dword(struct pci_dev *dev, int pos, u32 bits)
{
    return pcie_capability_clear_and_set_dword(dev, pos, 0, bits);
}
static inline int pcie_capability_clear_dword(struct pci_dev *dev, int pos, u32 bits)
{
    return pcie_capability_clear_and_set_dword(dev, pos, bits, 0);
}
static inline void *pci_host_bridge_priv(struct pci_host_bridge *bridge) { return bridge->private; }
static inline struct pci_host_bridge *pci_host_bridge_from_priv(void *priv)
{
    return (struct pci_host_bridge *)((char *)priv - offsetof(struct pci_host_bridge, private));
}
static inline void pci_set_host_bridge_release(struct pci_host_bridge *bridge,
        void (*release_fn)(struct pci_host_bridge *), void *release_data)
{
    bridge->release_fn = release_fn;
    bridge->release_data = release_data;
}
struct pci_host_bridge *pci_alloc_host_bridge(size_t priv);
struct pci_host_bridge *devm_pci_alloc_host_bridge(struct device *dev, size_t priv);
void pci_free_host_bridge(struct pci_host_bridge *bridge);
struct pci_host_bridge *pci_find_host_bridge(struct pci_bus *bus);
struct pci_bus *pci_find_bus(int domain, int busnr);
struct pci_bus *pci_find_next_bus(const struct pci_bus *from);
struct pci_dev *pci_get_slot(struct pci_bus *bus, unsigned int devfn);
struct pci_dev *pci_get_subsys(unsigned int vendor, unsigned int device,
                                unsigned int subvendor, unsigned int subdevice, struct pci_dev *from);
struct pci_dev *pci_get_base_class(unsigned int class, struct pci_dev *from);
int pci_dev_present(const struct pci_device_id *ids);
int pci_host_probe(struct pci_host_bridge *bridge);
int pci_scan_root_bus_bridge(struct pci_host_bridge *bridge);
struct pci_dev *pci_alloc_dev(struct pci_bus *bus);
struct pci_dev *pci_scan_single_device(struct pci_bus *bus, int devfn);
int pci_scan_bridge(struct pci_bus *bus, struct pci_dev *dev, int max, int pass);
unsigned int pci_scan_child_bus(struct pci_bus *bus);
unsigned char pci_bus_max_busnr(struct pci_bus *bus);
void pci_bus_add_device(struct pci_dev *dev);
void pci_bus_add_devices(struct pci_bus *bus);
void pci_walk_bus(struct pci_bus *top, int (*cb)(struct pci_dev *, void *), void *data);
void pci_walk_bus_locked(struct pci_bus *top, int (*cb)(struct pci_dev *, void *), void *data);
void pci_lock_rescan_remove(void);
void pci_unlock_rescan_remove(void);
unsigned int pci_rescan_bus(struct pci_bus *bus);
void pci_bus_remove_resources(struct pci_bus *bus);
void pci_stop_and_remove_bus_device(struct pci_dev *dev);
void pci_stop_and_remove_bus_device_locked(struct pci_dev *dev);
void pci_stop_root_bus(struct pci_bus *bus);
void pci_remove_root_bus(struct pci_bus *bus);
void pci_remove_bus(struct pci_bus *bus);
int pci_add_dynid(struct pci_driver *drv, unsigned int vendor, unsigned int device,
                  unsigned int subvendor, unsigned int subdevice, unsigned int class,
                  unsigned int class_mask, unsigned long driver_data);
const struct pci_device_id *pci_match_id(const struct pci_device_id *ids, struct pci_dev *pdev);
struct pci_dev *pci_get_device(unsigned int vendor, unsigned int device, struct pci_dev *from);
struct pci_dev *pci_get_class(unsigned int class, struct pci_dev *from);
struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int bus, unsigned int devfn);
int pci_scan_slot(struct pci_bus *bus, int devfn);
int __pci_register_driver(struct pci_driver *driver, struct module *owner, const char *name);
#define pci_register_driver(driver) __pci_register_driver(driver, THIS_MODULE, KBUILD_MODNAME)
void pci_unregister_driver(struct pci_driver *driver);
#define module_pci_driver(drv) module_driver(drv, pci_register_driver, pci_unregister_driver)
#define for_each_pci_dev(pdev) \
    for ((pdev) = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, NULL); (pdev); \
         (pdev) = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, (pdev)))
#endif

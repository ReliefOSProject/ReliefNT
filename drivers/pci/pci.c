/* SPDX-License-Identifier: Apache-2.0 */
#include "pci.h"
#include <linux/acpi.h>
#include <linux/delay.h>
#include <linux/pm_runtime.h>
#include <linux/pm_wakeup.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/array_size.h>
#include <linux/ctype.h>

int pci_select_bars(struct pci_dev *pdev, unsigned long flags)
{
    int mask = 0;
    for (int i = 0; i < PCI_STD_NUM_BARS; ++i)
        if (pci_resource_flags(pdev, i) & flags)
            mask |= 1 << i;
    return mask;
}
EXPORT_SYMBOL(pci_select_bars);

int pci_request_region(struct pci_dev *pdev, int bar, const char *name)
{
    if ((unsigned int)bar >= PCI_STD_NUM_BARS)
        return -EINVAL;
    struct resource *res = pci_resource_n(pdev, bar);
    if (!res->end)
        return 0;
    if (res->flags & (IORESOURCE_UNSET | IORESOURCE_DISABLED))
        return -EINVAL;
    struct resource *parent;
    switch (resource_type(res)) {
    case IORESOURCE_IO: parent = &ioport_resource; break;
    case IORESOURCE_MEM: parent = &iomem_resource; break;
    default: return -EINVAL;
    }
    struct resource *region = __request_region(parent, res->start, resource_size(res), name, 0);
    if (!region)
        return -EBUSY;
    return 0;
}
EXPORT_SYMBOL(pci_request_region);

void pci_release_region(struct pci_dev *pdev, int bar)
{
    if ((unsigned int)bar >= PCI_STD_NUM_BARS) return;
    struct resource *res = pci_resource_n(pdev, bar);
    if (!res->end || (res->flags & (IORESOURCE_UNSET | IORESOURCE_DISABLED))) return;
    if (resource_type(res) == IORESOURCE_IO) release_region(res->start, resource_size(res));
    else if (resource_type(res) == IORESOURCE_MEM) release_mem_region(res->start, resource_size(res));
}
EXPORT_SYMBOL(pci_release_region);

void pci_release_selected_regions(struct pci_dev *pdev, int bars)
{
    for (int i = PCI_STD_NUM_BARS - 1; i >= 0; --i)
        if (bars & (1 << i))
            pci_release_region(pdev, i);
}
EXPORT_SYMBOL(pci_release_selected_regions);

int pci_request_selected_regions(struct pci_dev *pdev, int bars, const char *name)
{
    for (int i = 0; i < PCI_STD_NUM_BARS; ++i) {
        if (!(bars & (1 << i)))
            continue;
        int ret = pci_request_region(pdev, i, name);
        if (ret) {
            pci_release_selected_regions(pdev, bars & ((1 << i) - 1));
            return ret;
        }
    }
    return 0;
}
EXPORT_SYMBOL(pci_request_selected_regions);

int pci_request_regions(struct pci_dev *pdev, const char *name)
{
    return pci_request_selected_regions(pdev, (1 << PCI_STD_NUM_BARS) - 1, name);
}
EXPORT_SYMBOL(pci_request_regions);

void pci_release_regions(struct pci_dev *pdev)
{
    pci_release_selected_regions(pdev, (1 << PCI_STD_NUM_BARS) - 1);
}
EXPORT_SYMBOL(pci_release_regions);

static int enable_bars(struct pci_dev *pdev, u16 requested)
{
    if (!pdev || pdev->hdr_type != PCI_HEADER_TYPE_NORMAL) return -ENODEV;
    if (atomic_inc_return(&pdev->enable_cnt) > 1) return 0;
    int power = pci_set_power_state(pdev, PCI_D0);
    if (power && power != -EIO) {
        atomic_dec(&pdev->enable_cnt);
        return power;
    }
    u16 command, wanted = 0;
    if (pci_read_config_word(pdev, PCI_COMMAND, &command) || command == UINT16_MAX)
        goto failed;
    for (int bar = 0; bar < PCI_STD_NUM_BARS; ++bar) {
        struct resource *res = pci_resource_n(pdev, bar);
        if (!res->flags || !res->start || (res->flags & (IORESOURCE_UNSET | IORESOURCE_DISABLED)))
            continue;
        if (res->flags & IORESOURCE_IO) wanted |= PCI_COMMAND_IO;
        if (res->flags & IORESOURCE_MEM) wanted |= PCI_COMMAND_MEMORY;
    }
    wanted &= requested;
    if ((command & wanted) != wanted) {
        u16 readback;
        if (pci_write_config_word(pdev, PCI_COMMAND, command | wanted) ||
            pci_read_config_word(pdev, PCI_COMMAND, &readback) || readback == UINT16_MAX ||
            (readback & wanted) != wanted) {
            pci_write_config_word(pdev, PCI_COMMAND, command);
            goto failed;
        }
    }
    if (!pci_dev_msi_enabled(pdev)) {
        int rc = acpi_pci_irq_enable(pdev);
        if (rc < 0) {
            pci_write_config_word(pdev, PCI_COMMAND, command);
            atomic_dec(&pdev->enable_cnt);
            return rc;
        }
        if (pdev->pin && (command & PCI_COMMAND_INTX_DISABLE))
            pci_intx(pdev, 1);
    }
    return 0;
failed:
    atomic_dec(&pdev->enable_cnt);
    return -EIO;
}

int pci_enable_device(struct pci_dev *dev)
{
    return enable_bars(dev, PCI_COMMAND_IO | PCI_COMMAND_MEMORY);
}
EXPORT_SYMBOL(pci_enable_device);

int pci_enable_device_mem(struct pci_dev *dev)
{
    return enable_bars(dev, PCI_COMMAND_MEMORY);
}
EXPORT_SYMBOL(pci_enable_device_mem);

static void change_master(struct pci_dev *dev, bool enable)
{
    u16 command;
    if (pci_read_config_word(dev, PCI_COMMAND, &command) || command == UINT16_MAX) return;
    u16 value = enable ? command | PCI_COMMAND_MASTER : command & ~PCI_COMMAND_MASTER;
    if (command != value && pci_write_config_word(dev, PCI_COMMAND, value)) return;
    if (!pci_read_config_word(dev, PCI_COMMAND, &command) && command != UINT16_MAX)
        dev->is_busmaster = (command & PCI_COMMAND_MASTER) != 0;
}

void pci_set_master(struct pci_dev *dev) { change_master(dev, true); }
EXPORT_SYMBOL(pci_set_master);
void pci_clear_master(struct pci_dev *dev) { change_master(dev, false); }
EXPORT_SYMBOL(pci_clear_master);

int pci_wait_for_pending(struct pci_dev *dev, int pos, u16 mask)
{
    for (unsigned int attempt = 0; attempt < 4; ++attempt) {
        if (attempt) msleep(100u << (attempt - 1));
        u16 status;
        if (!pci_read_config_word(dev, pos, &status) && !(status & mask)) return 1;
    }
    return 0;
}
EXPORT_SYMBOL(pci_wait_for_pending);

int pci_wait_for_pending_transaction(struct pci_dev *dev)
{
    return !pci_is_pcie(dev) || pci_wait_for_pending(dev, pci_pcie_cap(dev) + PCI_EXP_DEVSTA,
                                                    PCI_EXP_DEVSTA_TRPND);
}
EXPORT_SYMBOL(pci_wait_for_pending_transaction);

void pci_disable_device(struct pci_dev *dev)
{
    if (pci_is_enabled(dev) && atomic_dec_and_test(&dev->enable_cnt)) {
        pci_clear_master(dev);
        acpi_pci_irq_disable(dev);
    }
}
EXPORT_SYMBOL(pci_disable_device);

static int find_cap(struct pci_dev *dev, u8 link, int cap)
{
    u64 visited = 0;
    for (;;) {
        u8 pos, id;
        if (pci_read_config_byte(dev, link, &pos)) return -EIO;
        if (!pos) return 0;
        if (pos < 0x40 || (pos & 3)) return -EINVAL;
        u64 bit = 1ULL << (pos >> 2);
        if (visited & bit) return -EINVAL;
        if (pci_read_config_byte(dev, pos, &id) || id == 0xff) return -EIO;
        if (id == cap) return pos;
        visited |= bit;
        link = pos + PCI_CAP_LIST_NEXT;
    }
}

static int first_cap(struct pci_dev *dev, int cap)
{
    u16 status;
    if (pci_read_config_word(dev, PCI_STATUS, &status)) return -EIO;
    if (!(status & PCI_STATUS_CAP_LIST)) return 0;
    return find_cap(dev, dev->hdr_type == PCI_HEADER_TYPE_CARDBUS ?
                    PCI_CB_CAPABILITY_LIST : PCI_CAPABILITY_LIST, cap);
}

u8 pci_find_capability(struct pci_dev *dev, int cap)
{
    int pos = first_cap(dev, cap);
    return pos > 0 ? pos : 0;
}
EXPORT_SYMBOL(pci_find_capability);

u8 pci_find_next_capability(struct pci_dev *dev, u8 pos, int cap)
{
    if (pos < 0x40 || (pos & 3)) return 0;
    int next = find_cap(dev, pos + PCI_CAP_LIST_NEXT, cap);
    return next > 0 && next != pos ? next : 0;
}
EXPORT_SYMBOL(pci_find_next_capability);

/** @brief Find an extended capability after a previous match, or start at
 * offset 0x100. Stop on missing config space, invalid pointers or cycles. */
u16 pci_find_next_ext_capability(struct pci_dev *dev, u16 start, int cap)
{
    if (!dev || dev->cfg_size <= PCI_CFG_SPACE_SIZE) return 0;
    unsigned int pos = start ? start : PCI_CFG_SPACE_SIZE;
    DECLARE_BITMAP(visited, PCI_CFG_SPACE_EXP_SIZE / 4) = {0};
    while (pos >= PCI_CFG_SPACE_SIZE && pos <= (unsigned int)dev->cfg_size - 4 &&
           pos < PCI_CFG_SPACE_EXP_SIZE && !(pos & 3)) {
        if (test_and_set_bit(pos / 4, visited)) break;
        u32 header;
        if (pci_read_config_dword(dev, pos, &header) || !header || header == UINT32_MAX) break;
        if (pos != start && PCI_EXT_CAP_ID(header) == (unsigned int)cap) return pos;
        pos = PCI_EXT_CAP_NEXT(header);
    }
    return 0;
}
EXPORT_SYMBOL_GPL(pci_find_next_ext_capability);

u16 pci_find_ext_capability(struct pci_dev *dev, int cap)
{
    return pci_find_next_ext_capability(dev, 0, cap);
}
EXPORT_SYMBOL_GPL(pci_find_ext_capability);

u16 pci_find_vsec_capability(struct pci_dev *dev, u16 vendor, int cap)
{
    if (dev->vendor != vendor) return 0;
    u16 pos = 0;
    for (int i = 0; i < PCI_CFG_SPACE_EXP_SIZE / 8; ++i) {
        pos = pci_find_next_ext_capability(dev, pos, PCI_EXT_CAP_ID_VNDR);
        if (!pos || pos > dev->cfg_size - 8) break;
        u32 header;
        if (pci_read_config_dword(dev, pos + PCI_VNDR_HEADER, &header)) break;
        if (PCI_VNDR_HEADER_ID(header) == (unsigned int)cap) return pos;
    }
    return 0;
}
EXPORT_SYMBOL_GPL(pci_find_vsec_capability);

u16 pci_find_dvsec_capability(struct pci_dev *dev, u16 vendor, u16 dvsec)
{
    u16 pos = 0;
    for (int i = 0; i < PCI_CFG_SPACE_EXP_SIZE / 12; ++i) {
        pos = pci_find_next_ext_capability(dev, pos, PCI_EXT_CAP_ID_DVSEC);
        if (!pos || pos > dev->cfg_size - 12) break;
        u16 vid, id;
        if (pci_read_config_word(dev, pos + PCI_DVSEC_HEADER1, &vid) ||
            pci_read_config_word(dev, pos + PCI_DVSEC_HEADER2, &id)) break;
        if (vid == vendor && id == dvsec) return pos;
    }
    return 0;
}
EXPORT_SYMBOL_GPL(pci_find_dvsec_capability);

u64 pci_get_dsn(struct pci_dev *dev)
{
    int pos = pci_find_ext_capability(dev, PCI_EXT_CAP_ID_DSN);
    u32 low, high;
    if (!pos || pos > dev->cfg_size - PCI_EXT_CAP_DSN_SIZEOF ||
        pci_read_config_dword(dev, pos + 4, &low) || pci_read_config_dword(dev, pos + 8, &high))
        return 0;
    return ((u64)high << 32) | low;
}
EXPORT_SYMBOL_GPL(pci_get_dsn);

static const u8 pcie_control_regs[] = {
    PCI_EXP_DEVCTL, PCI_EXP_LNKCTL, PCI_EXP_SLTCTL, PCI_EXP_RTCTL,
    PCI_EXP_DEVCTL2, PCI_EXP_LNKCTL2, PCI_EXP_SLTCTL2,
};

static struct pci_cap_saved_state *find_cap_buffer(struct pci_dev *dev, u16 id, bool ext)
{
    struct pci_cap_saved_state *entry;
    hlist_for_each_entry(entry, &dev->saved_cap_space, next)
        if (entry->cap.cap_nr == id && entry->cap.cap_extended == ext) return entry;
    return NULL;
}

struct pci_cap_saved_state *pci_find_saved_cap(struct pci_dev *dev, char id)
{
    return find_cap_buffer(dev, (u8)id, false);
}

struct pci_cap_saved_state *pci_find_saved_ext_cap(struct pci_dev *dev, u16 id)
{
    return find_cap_buffer(dev, id, true);
}

static int add_cap_buffer(struct pci_dev *dev, u16 id, bool ext, unsigned int size)
{
    if (!(ext ? pci_find_ext_capability(dev, id) : pci_find_capability(dev, id))) return 0;
    struct pci_cap_saved_state *entry = find_cap_buffer(dev, id, ext);
    if (entry) return entry->cap.size == size ? 0 : -EINVAL;
    entry = kzalloc(sizeof(*entry) + size, GFP_KERNEL);
    if (!entry) return -ENOMEM;
    entry->cap.cap_nr = id;
    entry->cap.cap_extended = ext;
    entry->cap.size = size;
    hlist_add_head(&entry->next, &dev->saved_cap_space);
    return 0;
}

int pci_add_cap_save_buffer(struct pci_dev *dev, char id, unsigned int size)
{
    return add_cap_buffer(dev, (u8)id, false, size);
}

int pci_add_ext_cap_save_buffer(struct pci_dev *dev, u16 id, unsigned int size)
{
    return add_cap_buffer(dev, id, true, size);
}

void pci_allocate_cap_save_buffers(struct pci_dev *dev)
{
    pci_add_cap_save_buffer(dev, PCI_CAP_ID_EXP, ARRAY_SIZE(pcie_control_regs) * sizeof(u16));
    pci_add_cap_save_buffer(dev, PCI_CAP_ID_PCIX, sizeof(u16));
}

void pci_free_cap_save_buffers(struct pci_dev *dev)
{
    struct pci_cap_saved_state *entry;
    struct hlist_node *next;
    hlist_for_each_entry_safe(entry, next, &dev->saved_cap_space, next) {
        hlist_del(&entry->next);
        kfree(entry);
    }
}

int pci_save_state(struct pci_dev *dev)
{
    dev->state_saved = false;
    for (unsigned int i = 0; i < ARRAY_SIZE(dev->saved_config_space); ++i)
        if (pci_read_config_dword(dev, i * 4, &dev->saved_config_space[i])) return -EIO;
    if (pci_is_pcie(dev)) {
        struct pci_cap_saved_state *entry = pci_find_saved_cap(dev, PCI_CAP_ID_EXP);
        if (!entry) return -ENOMEM;
        u16 *regs = (u16 *)entry->cap.data;
        for (unsigned int i = 0; i < ARRAY_SIZE(pcie_control_regs); ++i)
            if (pcie_capability_read_word(dev, pcie_control_regs[i], regs + i)) return -EIO;
    }
    int pos = pci_find_capability(dev, PCI_CAP_ID_PCIX);
    if (pos) {
        struct pci_cap_saved_state *entry = pci_find_saved_cap(dev, PCI_CAP_ID_PCIX);
        if (!entry) return -ENOMEM;
        if (pci_read_config_word(dev, pos + PCI_X_CMD, (u16 *)entry->cap.data)) return -EIO;
    }
    dev->state_saved = true;
    return 0;
}
EXPORT_SYMBOL(pci_save_state);

/* Descending order restores 64-bit BAR high halves before low halves, then
 * command decoding. Bridge prefetch windows need a write even on a match. */
static void restore_config_space(struct pci_dev *dev)
{
    for (int i = ARRAY_SIZE(dev->saved_config_space) - 1; i >= 0; --i) {
        u32 old, value = dev->saved_config_space[i];
        bool force = dev->hdr_type == PCI_HEADER_TYPE_BRIDGE && i >= 9 && i <= 11;
        if (!force && !pci_read_config_dword(dev, i * 4, &old) && old == value) continue;
        int retries = dev->hdr_type == PCI_HEADER_TYPE_NORMAL && i >= 4 && i <= 9 ? 10 : 0;
        for (;;) {
            pci_write_config_dword(dev, i * 4, value);
            if (!retries-- || (!pci_read_config_dword(dev, i * 4, &old) && old == value)) break;
            mdelay(1);
        }
    }
}

static void pci_restore_rebar_state(struct pci_dev *dev)
{
    int pos = pci_find_ext_capability(dev, PCI_EXT_CAP_ID_REBAR);
    u32 ctrl;
    if (!pos || pci_read_config_dword(dev, pos + PCI_REBAR_CTRL, &ctrl)) return;
    unsigned int count = (ctrl & PCI_REBAR_CTRL_NBAR_MASK) >> PCI_REBAR_CTRL_NBAR_SHIFT;
    for (unsigned int i = 0; i < count && i < PCI_STD_NUM_BARS; ++i) {
        int reg = pos + PCI_REBAR_CTRL + i * 8;
        if (pci_read_config_dword(dev, reg, &ctrl)) return;
        unsigned int bar = ctrl & PCI_REBAR_CTRL_BAR_IDX;
        if (bar >= PCI_STD_NUM_BARS) continue;
        u64 size = pci_resource_len(dev, bar);
        if (size < (1U << 20) || (size & (size - 1))) continue;
        unsigned int encoding = __builtin_ctzll(size) - 20;
        if (encoding > (PCI_REBAR_CTRL_BAR_SIZE >> PCI_REBAR_CTRL_BAR_SHIFT)) continue;
        pci_write_config_dword(dev, reg, (ctrl & ~PCI_REBAR_CTRL_BAR_SIZE) |
                                         (encoding << PCI_REBAR_CTRL_BAR_SHIFT));
    }
}

void pci_restore_state(struct pci_dev *dev)
{
    if (!dev->state_saved) return;
    struct pci_cap_saved_state *entry = pci_find_saved_cap(dev, PCI_CAP_ID_EXP);
    if (entry) {
        const u16 *regs = (const u16 *)entry->cap.data;
        for (unsigned int i = 0; i < ARRAY_SIZE(pcie_control_regs); ++i)
            pcie_capability_write_word(dev, pcie_control_regs[i], regs[i]);
    }
    pci_restore_rebar_state(dev);
    restore_config_space(dev);
    entry = pci_find_saved_cap(dev, PCI_CAP_ID_PCIX);
    if (entry) {
        int pos = pci_find_capability(dev, PCI_CAP_ID_PCIX);
        if (pos) pci_write_config_word(dev, pos + PCI_X_CMD, *(u16 *)entry->cap.data);
    }
    pci_restore_msi_state(dev);
    dev->state_saved = false;
}
EXPORT_SYMBOL(pci_restore_state);

struct pci_saved_state {
    u32 config_space[16];
    struct pci_cap_saved_data cap[];
};

/* The opaque snapshot is self-contained. Align each payload for u32 accesses
 * even when the capability holds only a single 16-bit register. */
static size_t saved_cap_span(unsigned int size)
{
    return sizeof(struct pci_cap_saved_data) + (((size_t)size + 3) & ~(size_t)3);
}

struct pci_saved_state *pci_store_saved_state(struct pci_dev *dev)
{
    if (!dev->state_saved) return NULL;
    struct pci_cap_saved_state *slot;
    size_t total = sizeof(struct pci_saved_state) + sizeof(struct pci_cap_saved_data);
    hlist_for_each_entry(slot, &dev->saved_cap_space, next)
        total += saved_cap_span(slot->cap.size);
    struct pci_saved_state *state = kzalloc(total, GFP_KERNEL);
    if (!state) return NULL;
    memcpy(state->config_space, dev->saved_config_space, sizeof(state->config_space));
    u8 *cursor = (u8 *)state->cap;
    hlist_for_each_entry(slot, &dev->saved_cap_space, next) {
        memcpy(cursor, &slot->cap, sizeof(slot->cap) + slot->cap.size);
        cursor += saved_cap_span(slot->cap.size);
    }
    return state;
}
EXPORT_SYMBOL_GPL(pci_store_saved_state);

int pci_load_saved_state(struct pci_dev *dev, struct pci_saved_state *state)
{
    dev->state_saved = false;
    if (!state) return 0;
    memcpy(dev->saved_config_space, state->config_space, sizeof(state->config_space));
    struct pci_cap_saved_data *cap = state->cap;
    while (cap->size) {
        struct pci_cap_saved_state *slot = find_cap_buffer(dev, cap->cap_nr, cap->cap_extended);
        if (!slot || slot->cap.size != cap->size) return -EINVAL;
        memcpy(slot->cap.data, cap->data, cap->size);
        cap = (struct pci_cap_saved_data *)((u8 *)cap + saved_cap_span(cap->size));
    }
    dev->state_saved = true;
    return 0;
}
EXPORT_SYMBOL_GPL(pci_load_saved_state);

int pci_load_and_free_saved_state(struct pci_dev *dev, struct pci_saved_state **state)
{
    int rc = pci_load_saved_state(dev, *state);
    kfree(*state);
    return rc;
}
EXPORT_SYMBOL_GPL(pci_load_and_free_saved_state);

const char *pci_power_names[] = {
    "error", "D0", "D1", "D2", "D3hot", "D3cold", "unknown",
};
EXPORT_SYMBOL_GPL(pci_power_names);

static bool pci_no_d1d2(struct pci_dev *dev)
{
    return dev->no_d1d2 || (dev->bus && dev->bus->self && dev->bus->self->no_d1d2);
}

static int read_pmcsr(struct pci_dev *dev, u16 *control)
{
    if (!dev->pm_cap) return -EIO;
    if (pci_read_config_word(dev, dev->pm_cap + PCI_PM_CTRL, control) ||
        *control == UINT16_MAX) {
        dev->current_state = PCI_D3cold;
        return -EIO;
    }
    return 0;
}

void pci_update_current_state(struct pci_dev *dev, pci_power_t state)
{
    if (state == PCI_D3cold || !dev->pm_cap) {
        dev->current_state = state;
        return;
    }
    u16 ctrl;
    if (!read_pmcsr(dev, &ctrl))
        dev->current_state = ctrl & PCI_PM_CTRL_STATE_MASK;
}

void pci_pm_init(struct pci_dev *dev)
{
    dev->pm_cap = 0;
    dev->pme_support = 0;
    int pos = pci_find_capability(dev, PCI_CAP_ID_PM);
    u16 pmc;
    if (!pos || pos > PCI_CFG_SPACE_SIZE - 8 ||
        pci_read_config_word(dev, pos + PCI_PM_PMC, &pmc) ||
        (pmc & PCI_PM_CAP_VER_MASK) > 3) {
        pci_power_t state = acpi_pci_get_power_state(dev);
        dev->current_state = state == PCI_UNKNOWN ? PCI_D0 : state;
        return;
    }
    dev->pm_cap = pos;
    dev->d3hot_delay = PCI_PM_D3HOT_WAIT;
    dev->d3cold_delay = PCI_PM_D3COLD_WAIT;
    dev->d3cold_allowed = true;
    dev->bridge_d3 = pci_is_bridge(dev) && pci_is_pcie(dev) && acpi_pci_power_manageable(dev);
    dev->d1_support = !pci_no_d1d2(dev) && (pmc & PCI_PM_CAP_D1);
    dev->d2_support = !pci_no_d1d2(dev) && (pmc & PCI_PM_CAP_D2);
    dev->pme_support = (pmc & PCI_PM_CAP_PME_MASK) >> PCI_PM_CAP_PME_SHIFT;
    pci_update_current_state(dev, PCI_D0);
    if (dev->pme_support) {
        device_set_wakeup_capable(&dev->dev, true);
        dev->pme_poll = true;
        pci_pme_active(dev, false);
    }
}

int pci_platform_power_transition(struct pci_dev *dev, pci_power_t state)
{
    int ret = acpi_pci_set_power_state(dev, state);
    if (!ret) pci_update_current_state(dev, state);
    else if (!dev->pm_cap) dev->current_state = PCI_D0;
    return ret;
}
EXPORT_SYMBOL_GPL(pci_platform_power_transition);

static int set_child_state(struct pci_dev *child, void *state)
{
    child->current_state = *(pci_power_t *)state;
    return 0;
}

void pci_bus_set_current_state(struct pci_bus *bus, pci_power_t state)
{
    if (bus) pci_walk_bus(bus, set_child_state, &state);
}

static int resume_child(struct pci_dev *child, void *data)
{
    (void)data;
    pm_request_resume(&child->dev);
    return 0;
}

void pci_resume_bus(struct pci_bus *bus)
{
    if (bus) pci_walk_bus(bus, resume_child, NULL);
}

static void pci_power_delay(struct pci_dev *dev, pci_power_t state)
{
    if (state == PCI_D3hot) msleep(dev->d3hot_delay);
    else if (state == PCI_D2) udelay(200);
}

/** @brief Return one for a D0 transition that may have reset BARs. */
int pci_power_up(struct pci_dev *dev)
{
    pci_power_t prev = dev->current_state;
    if (acpi_pci_power_manageable(dev)) {
        int rc = acpi_pci_set_power_state(dev, PCI_D0);
        if (rc && prev == PCI_D3cold) return rc;
    }
    if (prev == PCI_D3cold && !dev->imm_ready) msleep(dev->d3cold_delay);
    if (!dev->pm_cap) {
        pci_power_t state = acpi_pci_get_power_state(dev);
        dev->current_state = state == PCI_UNKNOWN ? PCI_D0 : state;
        return -EIO;
    }
    u16 control;
    if (read_pmcsr(dev, &control)) return -EIO;
    pci_power_t old = control & PCI_PM_CTRL_STATE_MASK;
    bool reset = (old == PCI_D3hot || prev >= PCI_D3hot) &&
                 !(control & PCI_PM_CTRL_NO_SOFT_RESET);
    if (old != PCI_D0) {
        if (pci_write_config_word(dev, dev->pm_cap + PCI_PM_CTRL, 0)) return -EIO;
        pci_power_delay(dev, old);
    }
    dev->current_state = PCI_D0;
    return reset;
}

static int set_low_power(struct pci_dev *dev, pci_power_t state)
{
    if (!dev->pm_cap) return -EIO;
    if (dev->current_state != PCI_UNKNOWN && dev->current_state > state) return -EINVAL;
    if ((state == PCI_D1 && !dev->d1_support) || (state == PCI_D2 && !dev->d2_support))
        return -EIO;
    u16 ctrl;
    if (read_pmcsr(dev, &ctrl)) return -EIO;
    /* PME status is write-one-to-clear, only the wake path acknowledges it. */
    ctrl &= ~(PCI_PM_CTRL_PME_STATUS | PCI_PM_CTRL_STATE_MASK);
    if (pci_write_config_word(dev, dev->pm_cap + PCI_PM_CTRL, ctrl | state)) return -EIO;
    pci_power_delay(dev, state);
    pci_update_current_state(dev, state);
    return dev->current_state == PCI_D3cold ? -EIO : 0;
}

static int __pci_set_power_state(struct pci_dev *dev, pci_power_t state, bool locked)
{
    if (!dev) return -EINVAL;
    if (state > PCI_D3cold) state = PCI_D3cold;
    if (state < PCI_D0) state = PCI_D0;
    if (dev->current_state == state) return 0;
    if (state == PCI_D0) {
        int ret = pci_power_up(dev);
        if (ret < 0) return dev->current_state == PCI_D0 ? 0 : ret;
        pci_update_current_state(dev, PCI_D0);
        if (ret > 0 && !dev->mmio_always_on)
            for (int i = PCI_STD_RESOURCES; i <= PCI_ROM_RESOURCE; ++i)
                if (dev->resource[i].flags && !(dev->resource[i].flags & IORESOURCE_UNSET))
                    pci_update_resource(dev, i);
        return 0;
    }
    if ((state == PCI_D1 || state == PCI_D2) && pci_no_d1d2(dev)) return 0;
    if (state >= PCI_D3hot && (dev->dev_flags & PCI_DEV_FLAGS_NO_D3)) return 0;
    int rc = set_low_power(dev, state == PCI_D3cold ? PCI_D3hot : state);
    if (pci_platform_power_transition(dev, state)) return rc;
    if (dev->subordinate && dev->current_state == PCI_D3cold) {
        if (locked) pci_walk_bus_locked(dev->subordinate, set_child_state, &state);
        else pci_bus_set_current_state(dev->subordinate, state);
    }
    return 0;
}

int pci_set_power_state(struct pci_dev *dev, pci_power_t state)
{
    return __pci_set_power_state(dev, state, false);
}
EXPORT_SYMBOL(pci_set_power_state);

int pci_set_power_state_locked(struct pci_dev *dev, pci_power_t state)
{
    return __pci_set_power_state(dev, state, true);
}
EXPORT_SYMBOL(pci_set_power_state_locked);

void pci_config_pm_runtime_get(struct pci_dev *pdev)
{
    struct device *dev = &pdev->dev;
    if (dev->parent) pm_runtime_get_sync(dev->parent);
    pm_runtime_get_noresume(dev);
    pm_runtime_barrier(dev);
    if (pdev->current_state == PCI_D3cold) pm_runtime_resume(dev);
}

void pci_config_pm_runtime_put(struct pci_dev *pdev)
{
    struct device *dev = &pdev->dev;
    pm_runtime_put(dev);
    if (dev->parent) pm_runtime_put_sync(dev->parent);
}

bool pci_pme_capable(struct pci_dev *dev, pci_power_t state)
{
    return dev->pm_cap && state >= PCI_D0 && state <= PCI_D3cold &&
           (dev->pme_support & (1U << state));
}
EXPORT_SYMBOL(pci_pme_capable);

bool pci_check_pme_status(struct pci_dev *dev)
{
    u16 control;
    if (dev->current_state == PCI_D3cold || read_pmcsr(dev, &control) ||
        !(control & PCI_PM_CTRL_PME_STATUS)) return false;
    if (pci_write_config_word(dev, dev->pm_cap + PCI_PM_CTRL, control & ~PCI_PM_CTRL_PME_ENABLE))
        return false;
    return !!(control & PCI_PM_CTRL_PME_ENABLE);
}

struct pci_pme_device {
    struct list_head list;
    struct pci_dev *dev;
};
static DEFINE_MUTEX(pci_pme_list_mutex);
static LIST_HEAD(pci_pme_list);
static void pci_pme_list_scan(struct work_struct *work);
static DECLARE_DELAYED_WORK(pci_pme_work, pci_pme_list_scan);

static void pci_pme_list_scan(struct work_struct *work)
{
    (void)work;
    struct pci_pme_device *entry;
    mutex_lock(&pci_pme_list_mutex);
    list_for_each_entry(entry, &pci_pme_list, list) {
        struct pci_dev *dev = entry->dev;
        struct pci_dev *bridge = dev->bus ? dev->bus->self : NULL;
        if (bridge && bridge->current_state != PCI_D0) continue;
        if (pci_check_pme_status(dev)) pm_request_resume(&dev->dev);
    }
    if (!list_empty(&pci_pme_list)) schedule_delayed_work(&pci_pme_work, msecs_to_jiffies(1000));
    mutex_unlock(&pci_pme_list_mutex);
}

void pci_pme_active(struct pci_dev *dev, bool enable)
{
    if (!dev->pme_support) return;
    u16 ctrl;
    if (dev->current_state != PCI_D3cold && !read_pmcsr(dev, &ctrl)) {
        ctrl |= PCI_PM_CTRL_PME_STATUS;
        if (enable) ctrl |= PCI_PM_CTRL_PME_ENABLE;
        else ctrl &= ~PCI_PM_CTRL_PME_ENABLE;
        pci_write_config_word(dev, dev->pm_cap + PCI_PM_CTRL, ctrl);
    }
    if (!dev->pme_poll && enable) return;
    mutex_lock(&pci_pme_list_mutex);
    struct pci_pme_device *entry;
    list_for_each_entry(entry, &pci_pme_list, list) {
        if (entry->dev != dev) continue;
        if (!enable) {
            list_del(&entry->list);
            pci_dev_put(entry->dev);
            kfree(entry);
        }
        goto done;
    }
    if (enable) {
        entry = kzalloc(sizeof(*entry), GFP_KERNEL);
        if (entry) {
            entry->dev = pci_dev_get(dev);
            if (list_empty(&pci_pme_list))
                schedule_delayed_work(&pci_pme_work, msecs_to_jiffies(1000));
            list_add_tail(&entry->list, &pci_pme_list);
        }
    }
done:
    mutex_unlock(&pci_pme_list_mutex);
}
EXPORT_SYMBOL_GPL(pci_pme_active);

static int __pci_enable_wake(struct pci_dev *dev, pci_power_t state, bool enable)
{
    if (enable == dev->wakeup_prepared) return 0;
    if (enable && !pci_pme_capable(dev, state) && !pci_pme_capable(dev, PCI_D3cold))
        return -ENODEV;
    pci_pme_active(dev, enable);
    dev->wakeup_prepared = enable;
    return 0;
}

int pci_enable_wake(struct pci_dev *dev, pci_power_t state, bool enable)
{
    if (enable && !device_may_wakeup(&dev->dev)) return -EINVAL;
    return __pci_enable_wake(dev, state, enable);
}
EXPORT_SYMBOL(pci_enable_wake);

int pci_wake_from_d3(struct pci_dev *dev, bool enable)
{
    return pci_enable_wake(dev, pci_pme_capable(dev, PCI_D3cold) ? PCI_D3cold : PCI_D3hot, enable);
}
EXPORT_SYMBOL(pci_wake_from_d3);

static pci_power_t pci_target_state(struct pci_dev *dev, bool wake)
{
    if (acpi_pci_power_manageable(dev)) {
        pci_power_t preferred = acpi_pci_choose_state(dev);
        if (preferred < PCI_D0 || preferred > PCI_D3cold ||
            ((preferred == PCI_D1 || preferred == PCI_D2) && pci_no_d1d2(dev))) return PCI_D3hot;
        return preferred;
    }
    if (dev->current_state == PCI_D3cold) return PCI_D3cold;
    if (!dev->pm_cap) return PCI_D0;
    if (wake && dev->pme_support) {
        for (int state = PCI_D3hot; state > PCI_D0; --state)
            if (pci_pme_capable(dev, state)) return state;
        if (pci_pme_capable(dev, PCI_D0)) return PCI_D0;
    }
    return PCI_D3hot;
}

pci_power_t pci_choose_state(struct pci_dev *dev, pm_message_t state)
{
    return state.event == PM_EVENT_ON ? PCI_D0 : pci_target_state(dev, false);
}
EXPORT_SYMBOL(pci_choose_state);

bool pci_dev_run_wake(struct pci_dev *dev)
{
    if (!dev->pme_support || !pci_pme_capable(dev, pci_target_state(dev, true))) return false;
    if (device_can_wakeup(&dev->dev)) return true;
    for (struct pci_bus *bus = dev->bus; bus; bus = bus->parent)
        if (bus->bridge && device_can_wakeup(bus->bridge)) return true;
    return false;
}
EXPORT_SYMBOL_GPL(pci_dev_run_wake);

static int suspend_to_state(struct pci_dev *dev, pci_power_t state, bool wake)
{
    if (state == PCI_POWER_ERROR) return -EIO;
    __pci_enable_wake(dev, state, wake);
    int rc = pci_set_power_state(dev, state);
    if (rc) __pci_enable_wake(dev, state, false);
    return rc;
}

int pci_prepare_to_sleep(struct pci_dev *dev)
{
    bool wake = device_may_wakeup(&dev->dev);
    return suspend_to_state(dev, pci_target_state(dev, wake), wake);
}
EXPORT_SYMBOL(pci_prepare_to_sleep);

int pci_finish_runtime_suspend(struct pci_dev *dev)
{
    pci_power_t target = pci_target_state(dev, device_can_wakeup(&dev->dev));
    return suspend_to_state(dev, target, pci_dev_run_wake(dev));
}

int pci_back_from_sleep(struct pci_dev *dev)
{
    int ret = pci_set_power_state(dev, PCI_D0);
    if (!ret) pci_enable_wake(dev, PCI_D0, false);
    return ret;
}
EXPORT_SYMBOL(pci_back_from_sleep);

static int check_bridge_d3(struct pci_dev *dev, void *data)
{
    bool *allowed = data;
    if (dev->no_d3cold || !dev->d3cold_allowed || (dev->dev_flags & PCI_DEV_FLAGS_NO_D3) ||
        (device_may_wakeup(&dev->dev) && !pci_pme_capable(dev, PCI_D3cold)))
        *allowed = false;
    return !*allowed;
}

void pci_bridge_d3_update(struct pci_dev *dev)
{
    for (struct pci_bus *bus = dev->bus; bus && bus->self; bus = bus->parent) {
        struct pci_dev *parent = bus->self;
        bool allowed = pci_is_pcie(parent) && acpi_pci_power_manageable(parent);
        if (allowed) pci_walk_bus(bus, check_bridge_d3, &allowed);
        parent->bridge_d3 = allowed;
    }
}

void pci_d3cold_enable(struct pci_dev *dev)
{
    if (dev->no_d3cold) {
        dev->no_d3cold = false;
        pci_bridge_d3_update(dev);
    }
}
EXPORT_SYMBOL_GPL(pci_d3cold_enable);

void pci_d3cold_disable(struct pci_dev *dev)
{
    if (!dev->no_d3cold) {
        dev->no_d3cold = true;
        pci_bridge_d3_update(dev);
    }
}
EXPORT_SYMBOL_GPL(pci_d3cold_disable);

void pci_dev_lock(struct pci_dev *dev)
{
    device_lock(&dev->dev);
    pci_cfg_access_lock(dev);
}
EXPORT_SYMBOL_GPL(pci_dev_lock);

int pci_dev_trylock(struct pci_dev *dev)
{
    if (!device_trylock(&dev->dev)) return 0;
    if (pci_cfg_access_trylock(dev)) return 1;
    device_unlock(&dev->dev);
    return 0;
}
EXPORT_SYMBOL_GPL(pci_dev_trylock);

void pci_dev_unlock(struct pci_dev *dev)
{
    pci_cfg_access_unlock(dev);
    device_unlock(&dev->dev);
}
EXPORT_SYMBOL_GPL(pci_dev_unlock);

#define PCIE_RESET_READY_POLL_MS 60000

/* After reset the Command/Status dword reads as all ones until the function
 * can accept config writes. Use the Vendor ID for an RRS-visible root port. */
static int pci_dev_wait(struct pci_dev *dev)
{
    struct pci_dev *root = dev;
    while (root->bus && root->bus->self) root = root->bus->self;
    unsigned int remaining = PCIE_RESET_READY_POLL_MS;
    for (unsigned int delay = 1;;) {
        u32 value;
        if (pci_dev_is_disconnected(dev)) return -ENOTTY;
        int reg = root->config_rrs_sv ? PCI_VENDOR_ID : PCI_COMMAND;
        if (!pci_read_config_dword(dev, reg, &value) && value != UINT32_MAX &&
            (!root->config_rrs_sv || (u16)value != 1)) return 0;
        if (!remaining) return -ENOTTY;
        if (delay > remaining) delay = remaining;
        msleep(delay);
        remaining -= delay;
        if (delay < 1024) delay *= 2;
    }
}

static int wait_after_flr(struct pci_dev *dev)
{
    if (dev->imm_ready) return 0;
    msleep(100);
    return pci_dev_wait(dev);
}

int pcie_flr(struct pci_dev *dev)
{
    pci_wait_for_pending_transaction(dev);
    if (pcie_capability_set_word(dev, PCI_EXP_DEVCTL, PCI_EXP_DEVCTL_BCR_FLR)) return -EIO;
    return wait_after_flr(dev);
}
EXPORT_SYMBOL_GPL(pcie_flr);

int pcie_reset_flr(struct pci_dev *dev, bool probe)
{
    if ((dev->dev_flags & PCI_DEV_FLAGS_NO_FLR_RESET) || !(dev->devcap & PCI_EXP_DEVCAP_FLR))
        return -ENOTTY;
    return probe ? 0 : pcie_flr(dev);
}
EXPORT_SYMBOL_GPL(pcie_reset_flr);

static int pci_af_flr(struct pci_dev *dev, bool probe)
{
    u8 caps;
    int pos = pci_find_capability(dev, PCI_CAP_ID_AF);
    if (!pos || dev->dev_flags & PCI_DEV_FLAGS_NO_FLR_RESET ||
        pci_read_config_byte(dev, pos + PCI_AF_CAP, &caps) ||
        !(caps & PCI_AF_CAP_TP) || !(caps & PCI_AF_CAP_FLR)) return -ENOTTY;
    if (probe) return 0;
    pci_wait_for_pending(dev, pos + PCI_AF_CTRL, PCI_AF_STATUS_TP << 8);
    if (pci_write_config_byte(dev, pos + PCI_AF_CTRL, PCI_AF_CTRL_FLR)) return -EIO;
    return wait_after_flr(dev);
}

static int pci_pm_reset(struct pci_dev *dev, bool probe)
{
    u16 pmcsr;
    if ((dev->dev_flags & PCI_DEV_FLAGS_NO_PM_RESET) || read_pmcsr(dev, &pmcsr) ||
        (pmcsr & PCI_PM_CTRL_NO_SOFT_RESET)) return -ENOTTY;
    if (probe) return 0;
    if (dev->current_state != PCI_D0) return -EINVAL;
    int reg = dev->pm_cap + PCI_PM_CTRL;
    pmcsr &= ~(PCI_PM_CTRL_STATE_MASK | PCI_PM_CTRL_PME_STATUS);
    if (pci_write_config_word(dev, reg, pmcsr | PCI_D3hot)) return -EIO;
    pci_power_delay(dev, PCI_D3hot);
    if (pci_write_config_word(dev, reg, pmcsr)) return -EIO;
    pci_power_delay(dev, PCI_D3hot);
    return pci_dev_wait(dev);
}

void pci_reset_secondary_bus(struct pci_dev *bridge)
{
    u16 value;
    if (pci_read_config_word(bridge, PCI_BRIDGE_CONTROL, &value) || value == UINT16_MAX) return;
    if (pci_write_config_word(bridge, PCI_BRIDGE_CONTROL, value | PCI_BRIDGE_CTL_BUS_RESET)) return;
    msleep(2);
    pci_write_config_word(bridge, PCI_BRIDGE_CONTROL, value & ~PCI_BRIDGE_CTL_BUS_RESET);
}

int pci_bridge_secondary_bus_reset(struct pci_dev *bridge)
{
    if (!bridge->subordinate || (bridge->dev_flags & PCI_DEV_FLAGS_NO_BUS_RESET))
        return -ENOTTY;
    pci_reset_secondary_bus(bridge);
    msleep(pci_is_pcie(bridge) ? 100 : 1000);
    struct pci_dev *first = list_first_entry_or_null(&bridge->subordinate->devices,
                                                       struct pci_dev, bus_list);
    return first ? pci_dev_wait(first) : 0;
}
EXPORT_SYMBOL_GPL(pci_bridge_secondary_bus_reset);

/* A parent bridge is a function reset mechanism only for its sole child.
 * Probe again at execution time, since a sibling may have been hot-added. */
static int pci_reset_bus_function(struct pci_dev *dev, bool probe)
{
    struct pci_bus *bus = dev->bus;
    if (!bus || pci_is_root_bus(bus) || !bus->self || dev->subordinate ||
        ((dev->dev_flags | bus->self->dev_flags) & PCI_DEV_FLAGS_NO_BUS_RESET))
        return -ENOTTY;
    struct pci_dev *peer;
    list_for_each_entry(peer, &bus->devices, bus_list)
        if (peer != dev) return -ENOTTY;
    return probe ? 0 : pci_bridge_secondary_bus_reset(bus->self);
}

struct pci_reset_fn_method {
    int (*reset_fn)(struct pci_dev *dev, bool probe);
    const char *name;
};

/* Preserve method indices even on builds with no vendor or CXL reset hooks. */
static const struct pci_reset_fn_method pci_reset_fn_methods[PCI_NUM_RESET_METHODS] = {
#ifdef CONFIG_ACPI
    [2] = { pci_dev_acpi_reset, "acpi" },
#endif
    [3] = { pcie_reset_flr, "flr" },
    [4] = { pci_af_flr, "af_flr" },
    [5] = { pci_pm_reset, "pm" },
    [6] = { pci_reset_bus_function, "bus" },
};

bool pci_reset_supported(struct pci_dev *dev)
{
    return dev->reset_methods[0] != 0;
}

void pci_init_reset_methods(struct pci_dev *dev)
{
    unsigned int next = 0;
    memset(dev->reset_methods, 0, sizeof(dev->reset_methods));
    for (unsigned int id = 1; id < PCI_NUM_RESET_METHODS; ++id) {
        const struct pci_reset_fn_method *method = &pci_reset_fn_methods[id];
        if (!method->reset_fn) continue;
        int ret = method->reset_fn(dev, PCI_RESET_PROBE);
        if (!ret) dev->reset_methods[next++] = id;
        else if (ret != -ENOTTY) break;
    }
}

int __pci_reset_function_locked(struct pci_dev *dev)
{
    for (int i = 0; i < PCI_NUM_RESET_METHODS && dev->reset_methods[i]; ++i) {
        int id = dev->reset_methods[i];
        int ret = pci_reset_fn_methods[id].reset_fn(dev, PCI_RESET_DO_RESET);
        if (ret != -ENOTTY) return ret;
    }
    return -ENOTTY;
}
EXPORT_SYMBOL_GPL(__pci_reset_function_locked);

static void pci_dev_restore(struct pci_dev *dev)
{
    pci_restore_state(dev);
    const struct pci_error_handlers *ops = dev->driver ? dev->driver->err_handler : NULL;
    if (ops && ops->reset_done) ops->reset_done(dev);
}

static int pci_dev_save_and_disable(struct pci_dev *dev)
{
    const struct pci_error_handlers *ops = dev->driver ? dev->driver->err_handler : NULL;
    if (ops && ops->reset_prepare) ops->reset_prepare(dev);
    int ret = pci_set_power_state(dev, PCI_D0);
    if (!ret) ret = pci_save_state(dev);
    if (!ret && pci_write_config_word(dev, PCI_COMMAND, PCI_COMMAND_INTX_DISABLE)) {
        pci_restore_state(dev);
        ret = -EIO;
    }
    if (ret && ops && ops->reset_done) ops->reset_done(dev);
    return ret;
}

int pci_reset_function_locked(struct pci_dev *dev)
{
    if (!pci_reset_supported(dev)) return -ENOTTY;
    int ret = pci_dev_save_and_disable(dev);
    if (!ret) {
        ret = __pci_reset_function_locked(dev);
        pci_dev_restore(dev);
    }
    return ret;
}
EXPORT_SYMBOL_GPL(pci_reset_function_locked);

int pci_reset_function(struct pci_dev *dev)
{
    if (!pci_reset_supported(dev)) return -ENOTTY;
    struct pci_dev *bridge = pci_upstream_bridge(dev);
    if (bridge) pci_dev_lock(bridge);
    pci_dev_lock(dev);
    int ret = pci_reset_function_locked(dev);
    pci_dev_unlock(dev);
    if (bridge) pci_dev_unlock(bridge);
    return ret;
}
EXPORT_SYMBOL_GPL(pci_reset_function);

int pci_try_reset_function(struct pci_dev *dev)
{
    if (!pci_reset_supported(dev)) return -ENOTTY;
    if (!pci_dev_trylock(dev)) return -EAGAIN;
    int ret = pci_reset_function_locked(dev);
    pci_dev_unlock(dev);
    return ret;
}
EXPORT_SYMBOL_GPL(pci_try_reset_function);

struct pci_reset_bus_state {
    struct pci_dev **members;
    size_t count;
    int error;
};

static int collect_bus_member(struct pci_dev *dev, void *arg)
{
    struct pci_reset_bus_state *state = arg;
    if (dev->dev_flags & PCI_DEV_FLAGS_NO_BUS_RESET) {
        state->error = -ENOTTY;
        return 1;
    }
    if (state->members) state->members[state->count] = pci_dev_get(dev);
    state->count++;
    return 0;
}

static int probe_reset_bus(struct pci_bus *bus, struct pci_reset_bus_state *state)
{
    if (!bus || !bus->self || (bus->self->dev_flags & PCI_DEV_FLAGS_NO_BUS_RESET))
        return -ENOTTY;
    pci_walk_bus_locked(bus, collect_bus_member, state);
    return state->error;
}

int pci_probe_reset_bus(struct pci_bus *bus)
{
    struct pci_reset_bus_state state = {0};
    down_read(&pci_bus_sem);
    int rc = probe_reset_bus(bus, &state);
    up_read(&pci_bus_sem);
    return rc;
}
EXPORT_SYMBOL_GPL(pci_probe_reset_bus);

int pci_reset_bus(struct pci_dev *dev)
{
    struct pci_bus *bus = dev->bus;
    struct pci_reset_bus_state state = {0};
    struct pci_dev *bridge = NULL;
    size_t locked = 0, saved = 0;
    down_read(&pci_bus_sem);
    int rc = probe_reset_bus(bus, &state);
    if (rc) goto out;
    state.members = kcalloc(state.count, sizeof(*state.members), GFP_KERNEL);
    if (!state.members) { rc = -ENOMEM; goto out; }
    state.count = 0;
    bridge = pci_dev_get(bus->self);
    pci_walk_bus_locked(bus, collect_bus_member, &state);
    rc = -EAGAIN;
    if (!pci_dev_trylock(bridge)) goto out;
    while (locked < state.count && pci_dev_trylock(state.members[locked])) locked++;
    up_read(&pci_bus_sem);

    /* Only touch config space after locking the entire subtree. Neither
     * driver callbacks nor the reset delay may hold the topology lock. */
    if (locked == state.count) {
        rc = 0;
        while (saved < state.count) {
            rc = pci_dev_save_and_disable(state.members[saved]);
            if (rc) break;
            saved++;
        }
        if (!rc) rc = pci_bridge_secondary_bus_reset(bridge);
        for (size_t i = 0; i < saved; ++i) pci_dev_restore(state.members[i]);
    }
    while (locked) pci_dev_unlock(state.members[--locked]);
    pci_dev_unlock(bridge);
    goto release;
out:
    up_read(&pci_bus_sem);
release:
    if (state.members) {
        for (size_t i = 0; i < state.count; ++i) pci_dev_put(state.members[i]);
        kfree(state.members);
    }
    if (bridge) pci_dev_put(bridge);
    return rc;
}
EXPORT_SYMBOL_GPL(pci_reset_bus);

static ssize_t reset_method_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    (void)attr;
    int pos = 0;
    device_lock(dev);
    for (int i = 0; i < PCI_NUM_RESET_METHODS && pdev->reset_methods[i]; ++i) {
        const char *name = pci_reset_fn_methods[pdev->reset_methods[i]].name;
        pos += sysfs_emit_at(buf, pos, "%s%s", i ? " " : "", name);
    }
    device_unlock(dev);
    if (pos) pos += sysfs_emit_at(buf, pos, "\n");
    return pos;
}

static ssize_t reset_method_store(struct device *dev, struct device_attribute *attr,
                                  const char *buf, size_t count)
{
    (void)attr;
    struct pci_dev *pdev = to_pci_dev(dev);
    u8 order[PCI_NUM_RESET_METHODS] = {0};
    ssize_t ret = count;
    pci_config_pm_runtime_get(pdev);
    device_lock(dev);
    if (sysfs_streq(buf, "default")) {
        pci_init_reset_methods(pdev);
        goto done;
    }
    size_t pos = 0;
    unsigned int n = 0;
    while (pos < count) {
        while (pos < count && isspace(buf[pos])) pos++;
        if (pos == count) break;
        size_t start = pos;
        while (pos < count && !isspace(buf[pos])) pos++;
        unsigned int id;
        for (id = 1; id < PCI_NUM_RESET_METHODS; ++id) {
            const char *name = pci_reset_fn_methods[id].name;
            if (name && strlen(name) == pos - start && !memcmp(name, buf + start, pos - start))
                break;
        }
        if (id == PCI_NUM_RESET_METHODS || n == PCI_NUM_RESET_METHODS - 1 ||
            pci_reset_fn_methods[id].reset_fn(pdev, PCI_RESET_PROBE)) {
            ret = -EINVAL;
            goto done;
        }
        order[n++] = id;
    }
    memcpy(pdev->reset_methods, order, sizeof(order));
done:
    device_unlock(dev);
    pci_config_pm_runtime_put(pdev);
    return ret;
}
DEVICE_ATTR_RW(reset_method);

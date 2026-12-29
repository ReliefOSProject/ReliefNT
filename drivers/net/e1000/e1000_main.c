/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefos/driver.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/io.h>
#include <linux/pci.h>

static const struct reliefos_driver_kernel_api *kernel_api;

struct e1000_state;
static void e1000_release_rings(struct e1000_state *d);

static void e1000_log(enum console_log_level level, const char *message)
{
    if (kernel_api && kernel_api->console_log)
        kernel_api->console_log(level, "[e1000] %s\n", message);
}

#define E1000_VENDOR_INTEL 0x8086u
#define E1000_DEVICE_82540EM 0x100eu
#define E1000_DEVICE_82545EM 0x100fu
#define E1000_DEVICE_82543GC 0x1004u
#define E1000_DEVICE_82544GC 0x100du

#define E1000_REG_CTRL 0x0000u
#define E1000_REG_STATUS 0x0008u
#define E1000_REG_EERD 0x0014u
#define E1000_REG_ICR 0x00c0u
#define E1000_REG_IMC 0x00d8u
#define E1000_REG_RCTL 0x0100u
#define E1000_REG_TCTL 0x0400u
#define E1000_REG_TIPG 0x0410u
#define E1000_REG_RDBAL 0x2800u
#define E1000_REG_RDBAH 0x2804u
#define E1000_REG_RDLEN 0x2808u
#define E1000_REG_RDH 0x2810u
#define E1000_REG_RDT 0x2818u
#define E1000_REG_TDBAL 0x3800u
#define E1000_REG_TDBAH 0x3804u
#define E1000_REG_TDLEN 0x3808u
#define E1000_REG_TDH 0x3810u
#define E1000_REG_TDT 0x3818u
#define E1000_REG_MTA 0x5200u
#define E1000_REG_RAL 0x5400u
#define E1000_REG_RAH 0x5404u
#define E1000_REGISTER_BYTES (E1000_REG_RAH + sizeof(uint32_t))
#define E1000_CTRL_SLU (1u << 6)
#define E1000_CTRL_RST (1u << 26)
#define E1000_STATUS_LINK (1u << 1)

#define E1000_RCTL_EN (1u << 1)
#define E1000_RCTL_UPE (1u << 3)
#define E1000_RCTL_MPE (1u << 4)
#define E1000_RCTL_BAM (1u << 15)
#define E1000_RCTL_BSIZE_2048 (0u << 16)
#define E1000_RCTL_SECRC (1u << 26)
#define E1000_TCTL_EN (1u << 1)
#define E1000_TCTL_PSP (1u << 3)
#define E1000_RAH_AV (1u << 31)
#define E1000_RX_STATUS_DD 0x01u
#define E1000_RX_STATUS_EOP 0x02u
#define E1000_TX_STATUS_DD 0x01u
#define E1000_TX_CMD_EOP 0x01u
#define E1000_TX_CMD_IFCS 0x02u
#define E1000_TX_CMD_RS 0x08u

/* Linux e1000's default accommodates receive bursts while a task is running. */
#define E1000_RX_COUNT 256u
#define E1000_RX_REFILL_BATCH 8u
#define E1000_TX_COUNT 128u
#define E1000_BUFFER_SIZE 2048u
#define E1000_TX_WAIT_SPINS 250000u

struct e1000_rx_desc {
    uint64_t addr;
    uint16_t length;
    uint16_t checksum;
    uint8_t status;
    uint8_t errors;
    uint16_t special;
} __attribute__((packed));

struct e1000_tx_desc {
    uint64_t addr;
    uint16_t length;
    uint8_t cso;
    uint8_t cmd;
    uint8_t status;
    uint8_t css;
    uint16_t special;
} __attribute__((packed));

_Static_assert(E1000_RX_COUNT * sizeof(struct e1000_rx_desc) <= 4096,
               "RX descriptors must fit their allocated page");
_Static_assert(E1000_TX_COUNT * sizeof(struct e1000_tx_desc) <= 4096,
               "TX descriptors must fit their allocated page");

static const struct pci_device_id e1000_ids[] = {
    { PCI_DEVICE(E1000_VENDOR_INTEL, E1000_DEVICE_82540EM), .class = 0x020000, .class_mask = 0xffff00 },
    { PCI_DEVICE(E1000_VENDOR_INTEL, E1000_DEVICE_82545EM), .class = 0x020000, .class_mask = 0xffff00 },
    { PCI_DEVICE(E1000_VENDOR_INTEL, E1000_DEVICE_82543GC), .class = 0x020000, .class_mask = 0xffff00 },
    { PCI_DEVICE(E1000_VENDOR_INTEL, E1000_DEVICE_82544GC), .class = 0x020000, .class_mask = 0xffff00 },
    { }
};
MODULE_DEVICE_TABLE(pci, e1000_ids);

struct e1000_state {
    struct e1000_state *next;
    bool retained;
    uint32_t active;
    uint32_t pci_command_valid;
    uint16_t pci_command_original;
    struct pci_dev *pdev;
    struct net_device *netdev;
    struct napi_struct napi;
    uintptr_t mmio_base;
    volatile struct e1000_rx_desc *rx;
    volatile struct e1000_tx_desc *tx;
    dma_addr_t rx_phys;
    dma_addr_t tx_phys;
    dma_addr_t rx_buf_phys[E1000_RX_COUNT];
    dma_addr_t tx_buf_phys[E1000_TX_COUNT];
    uint8_t *rx_buf[E1000_RX_COUNT];
    uint8_t *tx_buf[E1000_TX_COUNT];
    uint32_t rx_index;
    uint32_t rx_refill_count;
    uint32_t tx_tail;
    struct kernel_spinlock carrier_lock;
    uint64_t carrier_tick;
    bool carrier_valid;
    bool carrier_up;
    uint8_t mac[6];
};

static struct e1000_state *devices;
static int probe_error, stop_error;
static bool registered;

static void e1000_cpu_relax(void)
{
    __asm__ volatile("pause");
}

static uint32_t e1000_reg_read(struct e1000_state *d, uint32_t offset)
{
    return readl((const void __iomem *)(d->mmio_base + offset));
}

static void e1000_reg_write(struct e1000_state *d, uint32_t offset, uint32_t value)
{
    writel(value, (void __iomem *)(d->mmio_base + offset));
}

/** @brief Read the full physical address of an assigned memory BAR0.
 * @param dev Borrowed PCI identity. @return Physical BAR base, or zero for I/O.
 * The provider validates and maps the extent before any register is accessed.
 */
static uint64_t e1000_bar0_mmio(struct pci_dev *dev)
{
    uint32_t low, high = 0;
    if (pci_read_config_dword(dev, PCI_BASE_ADDRESS_0, &low) ||
        (low & PCI_BASE_ADDRESS_SPACE_IO)) return 0;
    if ((low & PCI_BASE_ADDRESS_MEM_TYPE_MASK) == PCI_BASE_ADDRESS_MEM_TYPE_64 &&
        pci_read_config_dword(dev, PCI_BASE_ADDRESS_1, &high)) return 0;
    return ((uint64_t)high << 32) | (low & PCI_BASE_ADDRESS_MEM_MASK);
}

static int e1000_read_mac(struct e1000_state *d)
{
    uint32_t ral = e1000_reg_read(d, E1000_REG_RAL);
    uint32_t rah = e1000_reg_read(d, E1000_REG_RAH);
    d->mac[0] = (uint8_t)ral;
    d->mac[1] = (uint8_t)(ral >> 8);
    d->mac[2] = (uint8_t)(ral >> 16);
    d->mac[3] = (uint8_t)(ral >> 24);
    d->mac[4] = (uint8_t)rah;
    d->mac[5] = (uint8_t)(rah >> 8);
    if (!(rah & E1000_RAH_AV) || (d->mac[0] & 1u) || !(ral | (rah & 0xffff))) {
        for (unsigned word = 0; word < 3; ++word) {
            e1000_reg_write(d, E1000_REG_EERD, 1u | (word << 8));
            uint32_t value = 0;
            for (unsigned spin = 0; spin < E1000_TX_WAIT_SPINS; ++spin) {
                value = e1000_reg_read(d, E1000_REG_EERD);
                if (value & (1u << 4)) break;
                e1000_cpu_relax();
            }
            if (!(value & (1u << 4))) return -1;
            d->mac[word * 2] = (uint8_t)(value >> 16);
            d->mac[word * 2 + 1] = (uint8_t)(value >> 24);
        }
    }
    if ((d->mac[0] & 1u) || !(d->mac[0] | d->mac[1] |
        d->mac[2] | d->mac[3] | d->mac[4] | d->mac[5])) return -1;
    ral = (uint32_t)d->mac[0] |
          ((uint32_t)d->mac[1] << 8) |
          ((uint32_t)d->mac[2] << 16) |
          ((uint32_t)d->mac[3] << 24);
    rah = (uint32_t)d->mac[4] |
          ((uint32_t)d->mac[5] << 8) |
          E1000_RAH_AV;
    e1000_reg_write(d, E1000_REG_RAL, ral);
    e1000_reg_write(d, E1000_REG_RAH, rah);
    return 0;
}

/** @brief Allocate CPU-addressable DMA rings while retaining their bus addresses.
 * @return Zero when all descriptor and packet pages are ready, otherwise -1
 * after releasing every partially allocated page.
 * Task-context initialization before DMA is enabled on the PCI function.
 */
static int e1000_alloc_rings(struct e1000_state *d)
{
    struct device *dev = &d->pdev->dev;
    d->rx = dma_alloc_coherent(dev, 4096, &d->rx_phys, GFP_KERNEL);
    d->tx = dma_alloc_coherent(dev, 4096, &d->tx_phys, GFP_KERNEL);
    if (!d->rx || !d->tx) goto fail;
    for (uint32_t i = 0; i < E1000_RX_COUNT; ++i) {
        d->rx_buf[i] = dma_alloc_coherent(dev, E1000_BUFFER_SIZE, &d->rx_buf_phys[i], GFP_KERNEL);
        if (!d->rx_buf[i]) goto fail;
        d->rx[i].addr = d->rx_buf_phys[i];
    }
    for (uint32_t i = 0; i < E1000_TX_COUNT; ++i) {
        d->tx_buf[i] = dma_alloc_coherent(dev, E1000_BUFFER_SIZE, &d->tx_buf_phys[i], GFP_KERNEL);
        if (!d->tx_buf[i]) goto fail;
        d->tx[i].addr = d->tx_buf_phys[i];
        d->tx[i].status = E1000_TX_STATUS_DD;
    }
    return 0;
fail:
    e1000_release_rings(d);
    return -ENOMEM;
}

static void e1000_configure_rx_tx(struct e1000_state *d)
{
    e1000_reg_write(d, E1000_REG_RCTL, 0);
    e1000_reg_write(d, E1000_REG_TCTL, 0);
    e1000_reg_write(d, E1000_REG_IMC, 0xffffffffu);
    (void)e1000_reg_read(d, E1000_REG_ICR);

    for (uint32_t i = 0; i < 128; ++i) {
        e1000_reg_write(d, E1000_REG_MTA + i * 4u, 0);
    }

    e1000_reg_write(d, E1000_REG_RDBAL, (uint32_t)d->rx_phys);
    e1000_reg_write(d, E1000_REG_RDBAH, (uint32_t)(d->rx_phys >> 32));
    e1000_reg_write(d, E1000_REG_RDLEN, E1000_RX_COUNT * sizeof(struct e1000_rx_desc));
    e1000_reg_write(d, E1000_REG_RDH, 0);
    e1000_reg_write(d, E1000_REG_RDT, E1000_RX_COUNT - 1u);
    d->rx_index = 0;
    d->rx_refill_count = 0;

    e1000_reg_write(d, E1000_REG_TDBAL, (uint32_t)d->tx_phys);
    e1000_reg_write(d, E1000_REG_TDBAH, (uint32_t)(d->tx_phys >> 32));
    e1000_reg_write(d, E1000_REG_TDLEN, E1000_TX_COUNT * sizeof(struct e1000_tx_desc));
    e1000_reg_write(d, E1000_REG_TDH, 0);
    e1000_reg_write(d, E1000_REG_TDT, 0);
    d->tx_tail = 0;

    e1000_reg_write(d, E1000_REG_TIPG, 10u | (8u << 10) | (6u << 20));
    e1000_reg_write(d, E1000_REG_TCTL,
                    E1000_TCTL_EN | E1000_TCTL_PSP |
                        (0x10u << 4) | (0x40u << 12));
    e1000_reg_write(d, E1000_REG_RCTL,
                    E1000_RCTL_EN | E1000_RCTL_UPE | E1000_RCTL_MPE |
                        E1000_RCTL_BAM | E1000_RCTL_BSIZE_2048 |
                        E1000_RCTL_SECRC);
}

/** @brief Initialize a selected controller through an owned kernel MMIO alias.
 * @param d Per-function state with the PCI identity already selected.
 * @return None. On success, the device owns its mapping until fini; on failure,
 * the partially initialized state remains available for fini cleanup.
 * Task-context driver initialization; all PCI decode and bus-master bits are
 * disabled while the BAR is mapped. DMA buffer addresses remain physical for
 * device programming.
 */
static void e1000_hardware_init(struct e1000_state *d)
{
    struct pci_dev *dev = d->pdev;
    uint64_t mmio_phys;
    void *mmio_alias;
    uint16_t command;
    if (pci_read_config_word(dev, PCI_COMMAND, &command) || command == UINT16_MAX) return;
    d->pci_command_original = command;
    d->pci_command_valid = 1;
    command &= (uint16_t)~(PCI_COMMAND_IO | PCI_COMMAND_MEMORY |
                           PCI_COMMAND_MASTER);
    if (pci_write_config_word(dev, PCI_COMMAND, command)) return;

    mmio_phys = e1000_bar0_mmio(dev);
    if (!mmio_phys) {
        e1000_log(CONSOLE_LOG_ERROR, "BAR0 MMIO is unassigned or is an I/O BAR");
        return;
    }
    mmio_alias = kernel_api->map_mmio(mmio_phys, E1000_REGISTER_BYTES);
    if (!mmio_alias) {
        e1000_log(CONSOLE_LOG_ERROR, "BAR0 MMIO mapping failed");
        return;
    }
    d->mmio_base = (uintptr_t)mmio_alias;

    command |= PCI_COMMAND_MEMORY;
    if (pci_write_config_word(dev, PCI_COMMAND, command)) return;

    e1000_reg_write(d, E1000_REG_IMC, 0xffffffffu);
    e1000_reg_write(d, E1000_REG_RCTL, 0);
    e1000_reg_write(d, E1000_REG_TCTL, 0);
    (void)e1000_reg_read(d, E1000_REG_STATUS);
    kernel_api->sleep_ms(10);
    e1000_reg_write(d, E1000_REG_CTRL, e1000_reg_read(d, E1000_REG_CTRL) | E1000_CTRL_RST);
    kernel_api->sleep_ms(20);
    if (e1000_reg_read(d, E1000_REG_CTRL) & E1000_CTRL_RST) {
        e1000_log(CONSOLE_LOG_ERROR, "controller reset timed out");
        return;
    }
    e1000_reg_write(d, E1000_REG_IMC, 0xffffffffu);
    (void)e1000_reg_read(d, E1000_REG_ICR);
    if (e1000_read_mac(d) < 0) {
        e1000_log(CONSOLE_LOG_ERROR, "no valid hardware MAC in RAR or EEPROM");
        return;
    }
    e1000_reg_write(d, E1000_REG_CTRL, e1000_reg_read(d, E1000_REG_CTRL) | E1000_CTRL_SLU);
    if (e1000_alloc_rings(d) < 0) {
        e1000_log(CONSOLE_LOG_ERROR, "ring allocation failed");
        return;
    }
    pci_set_master(dev);
    if (!dev->is_busmaster) return;
    e1000_configure_rx_tx(d);
    d->active = 1;
    e1000_log(CONSOLE_LOG_INFO, "descriptor rings initialized; hardware MAC loaded");
}

/**
 * @brief Report link readiness using at most one STATUS read per tick.
 * @param context Pinned controller whose callbacks are still admitted.
 * @return Nonzero for carrier up. A caller without a tick service reads the
 * register directly; polling and descriptor handling otherwise remain independent.
 */
static int e1000_device_is_ready(void *context)
{
    struct e1000_state *d = context;
    if (!d->active) return 0;
    if (!kernel_api->ticks)
        return (e1000_reg_read(d, E1000_REG_STATUS) & E1000_STATUS_LINK) != 0;

    uint64_t flags;
    kernel_spin_lock_irqsave(&d->carrier_lock, &flags);
    uint64_t now = kernel_api->ticks();
    if (!d->carrier_valid || d->carrier_tick != now) {
        d->carrier_up = (e1000_reg_read(d, E1000_REG_STATUS) & E1000_STATUS_LINK) != 0;
        d->carrier_tick = now;
        d->carrier_valid = true;
    }
    bool up = d->carrier_up;
    kernel_spin_unlock_irqrestore(&d->carrier_lock, flags);
    return up;
}

/** @brief Publish one frame or report a busy descriptor without taking ownership.
 * @param context Active controller under network execution ownership.
 * @param frame Borrowed Ethernet frame. @param len Frame bytes excluding hardware FCS.
 * @return Zero when DMA owns the frame, or a negative input or ring-full error.
 */
static int e1000_device_send(void *context, const void *frame, uint32_t len)
{
    struct e1000_state *d=context;
    uint32_t index;
    uint32_t next;
    if (!d->active || !frame || len == 0 || len > E1000_BUFFER_SIZE) {
        return -1;
    }
    index = d->tx_tail;
    next = (index + 1u) % E1000_TX_COUNT;
    /* The tail must never catch an outstanding head. Reserve one slot to
     * distinguish a full ring from an empty one. */
    if (!(d->tx[index].status & E1000_TX_STATUS_DD) ||
        !(d->tx[next].status & E1000_TX_STATUS_DD)) return -EAGAIN;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    __builtin_memcpy(d->tx_buf[index], frame, len);
    d->tx[index].length = (uint16_t)len;
    d->tx[index].cso = 0;
    d->tx[index].cmd = E1000_TX_CMD_EOP | E1000_TX_CMD_IFCS | E1000_TX_CMD_RS;
    d->tx[index].status = 0;
    d->tx[index].css = 0;
    d->tx[index].special = 0;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    d->tx_tail = next;
    e1000_reg_write(d, E1000_REG_TDT, next);
    return 0;
}

/** @brief Return every recycled RX descriptor to hardware in one tail update.
 * @param d Active controller under network execution ownership.
 */
static void e1000_rx_refill(struct e1000_state *d)
{
    if (!d->rx_refill_count) return;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    uint32_t tail = (d->rx_index + E1000_RX_COUNT - 1u) % E1000_RX_COUNT;
    e1000_reg_write(d, E1000_REG_RDT, tail);
    d->rx_refill_count = 0;
}

/** @brief Consume one frame and amortize RX tail updates across a ready burst.
 * @param context Active controller under network execution ownership.
 * @param frame Writable receive buffer. @param capacity Buffer bytes.
 * @param out_len Optional frame length, cleared when no data is returned.
 * @return One for a frame, zero for no frame, or a negative descriptor error.
 */
static int e1000_device_poll(void *context, void *frame, uint32_t capacity, uint32_t *out_len)
{
    struct e1000_state *d=context;
    uint32_t index;
    uint32_t len;
    uint8_t status;
    int receive_error = 0;
    if (out_len) {
        *out_len = 0;
    }
    if (!d->active || !frame || !capacity) {
        return -1;
    }
    index = d->rx_index;
    status = d->rx[index].status;
    if ((status & E1000_RX_STATUS_DD) == 0) {
        e1000_rx_refill(d);
        return 0;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    len = d->rx[index].length;
    if ((status & E1000_RX_STATUS_EOP) == 0 || d->rx[index].errors ||
        len > E1000_BUFFER_SIZE || len > capacity) {
        receive_error = len > capacity ? -90 : -74;
        len = 0;
    }
    if (len) {
        __builtin_memcpy(frame, d->rx_buf[index], len);
    }
    d->rx[index].length = 0;
    d->rx[index].checksum = 0;
    d->rx[index].status = 0;
    d->rx[index].errors = 0;
    d->rx[index].special = 0;
    d->rx_index = (index + 1u) % E1000_RX_COUNT;
    if (++d->rx_refill_count == E1000_RX_REFILL_BATCH ||
        !(d->rx[d->rx_index].status & E1000_RX_STATUS_DD))
        e1000_rx_refill(d);
    if (out_len) {
        *out_len = len;
    }
    return receive_error ? receive_error : len ? 1 : 0;
}

/** @brief Return coherent mappings only after reset or pre-publication failure. */
static void e1000_release_rings(struct e1000_state *d)
{
    struct device *dev = &d->pdev->dev;
    for (unsigned int i = 0; i < E1000_RX_COUNT; ++i) {
        if (d->rx_buf[i])
            dma_free_coherent(dev, E1000_BUFFER_SIZE, d->rx_buf[i], d->rx_buf_phys[i]);
        d->rx_buf[i] = NULL;
    }
    for (unsigned int i = 0; i < E1000_TX_COUNT; ++i) {
        if (d->tx_buf[i])
            dma_free_coherent(dev, E1000_BUFFER_SIZE, d->tx_buf[i], d->tx_buf_phys[i]);
        d->tx_buf[i] = NULL;
    }
    if (d->rx) dma_free_coherent(dev, 4096, (void *)d->rx, d->rx_phys);
    if (d->tx) dma_free_coherent(dev, 4096, (void *)d->tx, d->tx_phys);
    d->rx = NULL;
    d->tx = NULL;
    d->active = 0;
}

/** @brief Stop one controller and release resources only after confirmed reset.
 * @param d Exclusive device after callback drain, including partial probes.
 * @return Zero when safe, or -ETIMEDOUT while retaining memory and MMIO.
 */
static int e1000_stop_device(struct e1000_state *d)
{
    uintptr_t mmio_alias=d->mmio_base;
    if (mmio_alias) {
        e1000_reg_write(d,E1000_REG_RCTL,0);
        e1000_reg_write(d,E1000_REG_TCTL,0);
        e1000_reg_write(d,E1000_REG_IMC,0xffffffffu);
        (void)e1000_reg_read(d,E1000_REG_STATUS);
        kernel_api->sleep_ms(10);
    }
    if (d->pci_command_valid) pci_clear_master(d->pdev);
    if (mmio_alias) {
        e1000_reg_write(d,E1000_REG_CTRL,e1000_reg_read(d,E1000_REG_CTRL)|E1000_CTRL_RST);
        kernel_api->sleep_ms(20);
        if (e1000_reg_read(d,E1000_REG_CTRL)&E1000_CTRL_RST) return -110;
    }
    e1000_release_rings(d);
    if (mmio_alias) kernel_api->unmap_mmio((void *)mmio_alias,E1000_REGISTER_BYTES);
    if (d->pci_command_valid)
        pci_write_config_word(d->pdev, PCI_COMMAND, d->pci_command_original);
    return 0;
}

static u32 e1000_get_link(struct net_device *dev)
{
    bool ready = e1000_device_is_ready(netdev_priv(dev));
    if (ready) netif_carrier_on(dev);
    else netif_carrier_off(dev);
    return ready;
}

static netdev_tx_t e1000_xmit(struct sk_buff *skb, struct net_device *dev)
{
    int ret = skb_linearize(skb);
    if (!ret) ret = e1000_device_send(netdev_priv(dev), skb->data, skb->len);
    if (ret == -EAGAIN) return NETDEV_TX_BUSY;
    if (ret) {
        ++dev->stats.tx_dropped;
        ++dev->stats.tx_errors;
        dev_kfree_skb_any(skb);
    } else {
        ++dev->stats.tx_packets;
        dev->stats.tx_bytes += skb->len;
        dev_consume_skb_any(skb);
    }
    return NETDEV_TX_OK;
}

/** @brief Drain only ready RX descriptors, preserving a pending frame on allocation failure. */
static int e1000_napi_poll(struct napi_struct *napi, int budget)
{
    struct net_device *dev = napi->dev;
    struct e1000_state *d = netdev_priv(dev);
    int done = 0;
    while (done < budget && (d->rx[d->rx_index].status & E1000_RX_STATUS_DD)) {
        struct sk_buff *skb = netdev_alloc_skb_ip_align(dev, E1000_BUFFER_SIZE);
        if (!skb) { napi->poll_error = -ENOMEM; break; }
        uint32_t len;
        int ret = e1000_device_poll(d, skb->data, E1000_BUFFER_SIZE, &len);
        ++done;
        if (ret <= 0 || len < ETH_HLEN) {
            dev_kfree_skb_any(skb);
            ++dev->stats.rx_errors;
            napi->poll_error = ret < 0 ? ret : -EBADMSG;
            continue;
        }
        skb_put(skb, len);
        ++dev->stats.rx_packets;
        dev->stats.rx_bytes += len;
        skb->protocol = eth_type_trans(skb, dev);
        netif_receive_skb(skb);
    }
    e1000_rx_refill(d);
    if (done < budget) napi_complete_done(napi, done);
    return done;
}

static int e1000_open(struct net_device *dev)
{
    napi_enable(dev->napi);
    netif_start_queue(dev);
    return 0;
}

static int e1000_close(struct net_device *dev)
{
    netif_stop_queue(dev);
    napi_disable(dev->napi);
    return 0;
}

static const struct net_device_ops e1000_netdev_ops = {
    .ndo_open = e1000_open, .ndo_stop = e1000_close, .ndo_start_xmit = e1000_xmit,
};
static const struct ethtool_ops e1000_ethtool_ops = { .get_link = e1000_get_link };

/** @brief Revoke packet callbacks first. Quarantine failed resets with their PCI and DMA pins. */
static void e1000_release(struct e1000_state *d)
{
    unregister_netdev(d->netdev);
    int ret = d->netdev->ifindex ? -EBUSY : e1000_stop_device(d);
    if (ret) {
        d->retained = true;
        if (!stop_error) stop_error = ret;
        return;
    }
    struct e1000_state **link = &devices;
    while (*link && *link != d) link = &(*link)->next;
    if (*link) *link = d->next;
    netif_napi_del(&d->napi);
    pci_dev_put(d->pdev);
    free_netdev(d->netdev);
}

static int e1000_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    struct net_device *dev = alloc_etherdev(sizeof(struct e1000_state));
    int ret = -ENOMEM;
    if (!dev) goto fail;
    struct e1000_state *d = netdev_priv(dev);
    d->next = devices;
    devices = d;
    d->pdev = pci_dev_get(pdev);
    d->netdev = dev;
    SET_NETDEV_DEV(dev, &pdev->dev);
    dev->netdev_ops = &e1000_netdev_ops;
    dev->ethtool_ops = &e1000_ethtool_ops;
    netif_napi_add(dev, &d->napi, e1000_napi_poll);
    ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
    if (ret) ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (!ret) {
        e1000_hardware_init(d);
        if (!d->active) ret = -ENODEV;
    }
    if (!ret) {
        eth_hw_addr_set(dev, d->mac);
        ret = register_netdev(dev);
    }
    if (!ret) {
        pci_set_drvdata(pdev, dev);
        return 0;
    }
    e1000_release(d);
fail:
    if (!probe_error) probe_error = ret;
    return ret;
}

static void e1000_remove(struct pci_dev *pdev)
{
    struct net_device *dev = pci_get_drvdata(pdev);
    pci_set_drvdata(pdev, NULL);
    if (dev) e1000_release(netdev_priv(dev));
}

static struct pci_driver e1000_driver = {
    .name = "e1000", .id_table = e1000_ids,
    .probe = e1000_probe, .remove = e1000_remove,
};

static int e1000_driver_init(const struct reliefos_driver_kernel_api *api)
{
    if (!api || api->abi_version != RELIEFOS_DRIVER_ABI_VERSION ||
        api->struct_size < RELIEFOS_DRIVER_LOG_API_SIZE || !api->console_log ||
        !api->map_mmio || !api->unmap_mmio || !api->sleep_ms || !api->report_teardown_failure)
        return -EINVAL;
    if (registered || devices) return -EBUSY;
    kernel_api = api;
    probe_error = stop_error = 0;
    int ret = pci_register_driver(&e1000_driver);
    if (ret) return ret;
    if (!devices || stop_error) {
        pci_unregister_driver(&e1000_driver);
        return stop_error ? stop_error : probe_error ? probe_error : -ENODEV;
    }
    registered = true;
    return 0;
}

static void e1000_driver_fini(void)
{
    stop_error = 0;
    for (struct e1000_state *d = devices, *next; d; d = next) {
        next = d->next;
        if (d->retained) e1000_release(d);
    }
    if (registered) {
        pci_unregister_driver(&e1000_driver);
        registered = false;
    }
    if (stop_error) kernel_api->report_teardown_failure(stop_error);
    else kernel_api = NULL;
}

const struct reliefos_driver_module e1000_driver_module = {
    .magic = RELIEFOS_DRIVER_MODULE_MAGIC,
    .abi_version = RELIEFOS_DRIVER_ABI_VERSION,
    .struct_size = sizeof(struct reliefos_driver_module),
    .kind = RELIEFOS_DRIVER_KIND_NETWORK,
    .name = "e1000",
    .version = 1U,
    .reserved = 0,
    .init = e1000_driver_init,
    .fini = e1000_driver_fini,
};

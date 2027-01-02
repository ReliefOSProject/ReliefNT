/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <asm/byteorder.h>
#include <linux/byteorder/generic.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/module.h>
#include <linux/pci.h>

/* 82545EM BAR0 and legacy descriptor fields used by the device model. */
#define E1000_VENDOR_INTEL 0x8086u
#define E1000_DEVICE_82545EM 0x100fu
#define E1000_REG_CTRL 0x0000u
#define E1000_REG_STATUS 0x0008u
#define E1000_REG_RCTL 0x0100u
#define E1000_REG_RDBAL 0x2800u
#define E1000_REG_RDBAH 0x2804u
#define E1000_REG_RDLEN 0x2808u
#define E1000_REG_RDT 0x2818u
#define E1000_REG_TDBAL 0x3800u
#define E1000_REG_TDBAH 0x3804u
#define E1000_REG_TDLEN 0x3808u
#define E1000_REG_TDT 0x3818u
#define E1000_REG_RAL 0x5400u
#define E1000_REG_RAH 0x5404u
#define E1000_REGISTER_BYTES 0x5408u
#define E1000_CTRL_SLU (1u << 6)
#define E1000_CTRL_RST (1u << 26)
#define E1000_STATUS_LINK (1u << 1)
#define E1000_RCTL_EN (1u << 1)
#define E1000_RAH_AV (1u << 31)
#define E1000_RX_STATUS_DD 1u
#define E1000_RX_STATUS_EOP 2u
#define E1000_TX_STATUS_DD 1u
#define E1000_RX_COUNT 256u
#define E1000_TX_COUNT 128u
#define RING_ALLOCATIONS (E1000_RX_COUNT + E1000_TX_COUNT + 2)
#define RX_FRAME_SIZE 1460u

struct rx_descriptor {
    u64 addr;
    u16 length, checksum;
    u8 status, errors;
    u16 special;
};

struct tx_descriptor {
    u64 addr;
    u16 length;
    u8 cso, cmd, status, css;
    u16 special;
};

_Static_assert(sizeof(struct rx_descriptor) == 16, "82545EM RX descriptor size");
_Static_assert(sizeof(struct tx_descriptor) == 16, "82545EM TX descriptor size");

struct dma_buffer {
    void *cpu;
    size_t size;
    dma_addr_t bus;
};

struct test_controller {
    struct pci_dev pci;
    u64 dma_mask;
    u32 regs[E1000_REGISTER_BYTES / sizeof(u32)];
    u16 command;
    bool region, mapped, reset_stuck, fail_map, transactions_pending;
    int register_error;
    size_t dma_live, dma_limit;
    dma_addr_t dma_next;
    struct dma_buffer dma[RING_ALLOCATIONS];
    struct napi_struct *napi;
    unsigned int received;
    u8 next_payload;
    bool fail_skb_alloc;
};

static struct test_controller primary, secondary;
static struct pci_driver *driver;
static unsigned int netdev_count, skb_count;
static u64 ticks;

struct module __this_module;
int init_module(void);
void cleanup_module(void);

int __pci_register_driver(struct pci_driver *candidate, struct module *owner, const char *name)
{
    assert(!driver && owner == &__this_module && strcmp(name, "e1000") == 0);
    driver = candidate;
    return 0;
}

void pci_unregister_driver(struct pci_driver *candidate)
{
    assert(driver == candidate && !netdev_count);
    driver = NULL;
}

static struct test_controller *controller(const struct pci_dev *pdev)
{
    return container_of(pdev, struct test_controller, pci);
}

static struct test_controller *net_controller(const struct net_device *dev)
{
    return controller(to_pci_dev(dev->dev.parent));
}

u64 time_ticks(void)
{
    return ticks;
}

int _printk(const char *format, ...)
{
    (void)format;
    return 0;
}

int pci_read_config_word(const struct pci_dev *pdev, int where, u16 *value)
{
    assert(where == PCI_COMMAND);
    *value = controller(pdev)->command;
    return 0;
}

int pci_write_config_word(const struct pci_dev *pdev, int where, u16 value)
{
    assert(where == PCI_COMMAND);
    controller(pdev)->command = value;
    return 0;
}

int pci_request_region(struct pci_dev *pdev, int bar, const char *name)
{
    struct test_controller *test = controller(pdev);
    assert(bar == 0 && strcmp(name, "e1000") == 0);
    assert(!test->region && !(test->command & (PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)));
    test->region = true;
    return 0;
}

void pci_release_region(struct pci_dev *pdev, int bar)
{
    struct test_controller *test = controller(pdev);
    assert(bar == 0 && test->region && !test->mapped);
    test->region = false;
}

void __iomem *pci_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen)
{
    struct test_controller *test = controller(pdev);
    assert(bar == 0 && test->region && !test->mapped && maxlen == sizeof(test->regs));
    if (test->fail_map) return NULL;
    test->mapped = true;
    return test->regs;
}

void pci_iounmap(struct pci_dev *pdev, void __iomem *map)
{
    struct test_controller *test = controller(pdev);
    assert(test->mapped && map == test->regs && !(test->command & PCI_COMMAND_MASTER));
    test->mapped = false;
}

void pci_set_master(struct pci_dev *pdev)
{
    struct test_controller *test = controller(pdev);
    assert(test->mapped && test->dma_live == RING_ALLOCATIONS);
    test->command |= PCI_COMMAND_MASTER;
    pdev->is_busmaster = 1;
}

void pci_clear_master(struct pci_dev *pdev)
{
    controller(pdev)->command &= ~PCI_COMMAND_MASTER;
    pdev->is_busmaster = 0;
}

int pci_wait_for_pending_transaction(struct pci_dev *pdev)
{
    return !controller(pdev)->transactions_pending;
}

void msleep(unsigned int milliseconds)
{
    assert(milliseconds == 10 || milliseconds == 20);
    struct test_controller *controllers[] = { &primary, &secondary };
    for (size_t i = 0; i < ARRAY_SIZE(controllers); ++i) {
        struct test_controller *test = controllers[i];
        if (test->mapped && !test->reset_stuck)
            test->regs[E1000_REG_CTRL / 4] &= ~E1000_CTRL_RST;
    }
}

void *dma_alloc_coherent(struct device *dev, size_t size, dma_addr_t *bus, gfp_t flags)
{
    struct test_controller *test = controller(to_pci_dev(dev));
    assert(flags == GFP_KERNEL && dma_get_mask(dev) == DMA_BIT_MASK(64));
    assert(test->mapped && (test->command & PCI_COMMAND_MEMORY) && !(test->command & PCI_COMMAND_MASTER));
    if (test->dma_live == test->dma_limit) return NULL;
    assert(test->dma_live < ARRAY_SIZE(test->dma));
    size_t slot = 0;
    while (test->dma[slot].cpu) ++slot;
    void *cpu = calloc(1, size);
    assert(cpu);
    *bus = test->dma_next;
    test->dma_next += 4096;
    test->dma[slot] = (struct dma_buffer){ .cpu = cpu, .size = size, .bus = *bus };
    ++test->dma_live;
    return cpu;
}

void dma_free_coherent(struct device *dev, size_t size, void *cpu, dma_addr_t bus)
{
    struct test_controller *test = controller(to_pci_dev(dev));
    assert(!(test->command & PCI_COMMAND_MASTER) && !test->transactions_pending);
    for (size_t i = 0; i < ARRAY_SIZE(test->dma); ++i) {
        if (test->dma[i].cpu != cpu) continue;
        assert(test->dma[i].bus == bus && test->dma[i].size == size && test->dma_live);
        free(cpu);
        test->dma[i] = (struct dma_buffer){0};
        --test->dma_live;
        return;
    }
    assert(!"DMA allocation is missing");
}

struct net_device *alloc_etherdev_mqs(int private, unsigned int txqs, unsigned int rxqs)
{
    assert(txqs == 1 && rxqs == 1 && private > 0);
    size_t padding = NETDEV_ALIGN - 1;
    size_t bytes = ((sizeof(struct net_device) + padding) & ~padding) +
                   (((size_t)private + padding) & ~padding);
    struct net_device *dev = aligned_alloc(NETDEV_ALIGN, bytes);
    assert(dev);
    memset(dev, 0, bytes);
    dev->_tx = calloc(1, sizeof(*dev->_tx));
    assert(dev->_tx);
    ++netdev_count;
    return dev;
}

void free_netdev(struct net_device *dev)
{
    assert(!net_controller(dev)->napi && netdev_count);
    free(dev->_tx);
    free(dev);
    --netdev_count;
}

void netif_napi_add_weight(struct net_device *dev, struct napi_struct *napi,
                           int (*poll)(struct napi_struct *, int), int weight)
{
    struct test_controller *test = net_controller(dev);
    assert(!test->napi && weight == NAPI_POLL_WEIGHT);
    test->napi = napi;
    napi->dev = dev;
    napi->poll = poll;
}

void netif_napi_del(struct napi_struct *napi)
{
    struct test_controller *test = net_controller(napi->dev);
    assert(test->napi == napi);
    test->napi = NULL;
}

void napi_enable(struct napi_struct *napi)
{
    assert(net_controller(napi->dev)->napi == napi);
}

void napi_disable(struct napi_struct *napi)
{
    assert(net_controller(napi->dev)->napi == napi);
}

bool napi_complete_done(struct napi_struct *napi, int done)
{
    assert(net_controller(napi->dev)->napi == napi && done >= 0);
    return true;
}

int register_netdev(struct net_device *dev)
{
    struct test_controller *test = net_controller(dev);
    assert(test->command & PCI_COMMAND_MASTER);
    assert(test->regs[E1000_REG_RCTL / 4] & E1000_RCTL_EN);
    if (test->register_error) return test->register_error;
    assert(dev->reg_state == NETREG_UNINITIALIZED);
    dev->reg_state = NETREG_REGISTERED;
    return dev->netdev_ops->ndo_open(dev);
}

void unregister_netdev(struct net_device *dev)
{
    if (dev->reg_state != NETREG_REGISTERED) return;
    assert(net_controller(dev)->command & PCI_COMMAND_MASTER);
    assert(dev->netdev_ops->ndo_stop(dev) == 0);
    dev->reg_state = NETREG_UNREGISTERED;
}

struct sk_buff *__netdev_alloc_skb(struct net_device *dev, unsigned int len, gfp_t flags)
{
    assert(flags == GFP_ATOMIC);
    if (net_controller(dev)->fail_skb_alloc) return NULL;
    struct sk_buff *skb = calloc(1, sizeof(*skb) + len);
    assert(skb);
    skb->dev = dev;
    skb->head = skb->data = (u8 *)(skb + 1);
    skb->end = len;
    ++skb_count;
    return skb;
}

int __skb_linearize(struct sk_buff *skb)
{
    assert(skb_is_nonlinear(skb));
    return -ENOMEM;
}

void kfree_skb(struct sk_buff *skb)
{
    assert(skb_count);
    --skb_count;
    free(skb);
}

__be16 eth_type_trans(struct sk_buff *skb, struct net_device *dev)
{
    assert(skb->dev == dev && skb->len >= ETH_HLEN);
    return cpu_to_be16(ETH_P_IP);
}

int netif_receive_skb(struct sk_buff *skb)
{
    struct test_controller *test = net_controller(skb->dev);
    assert(skb->len == RX_FRAME_SIZE && skb->protocol == cpu_to_be16(ETH_P_IP));
    for (size_t i = 0; i < skb->len; ++i) assert(skb->data[i] == test->next_payload);
    ++test->next_payload;
    ++test->received;
    kfree_skb(skb);
    return NET_RX_SUCCESS;
}

static void set_up(struct test_controller *test, resource_size_t bar, dma_addr_t dma,
                   u32 mac_low)
{
    test->pci.resource[0] = (struct resource){
        .start = bar, .end = bar + sizeof(test->regs) - 1, .flags = IORESOURCE_MEM,
    };
    test->pci.dev.dma_mask = &test->dma_mask;
    test->pci.dev.init_name = "fixture-e1000";
    test->command = PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
    test->regs[E1000_REG_STATUS / 4] = E1000_STATUS_LINK;
    test->regs[E1000_REG_RAL / 4] = mac_low;
    test->regs[E1000_REG_RAH / 4] = E1000_RAH_AV | 0x9729;
    test->dma_limit = RING_ALLOCATIONS;
    test->dma_next = dma;
}

static void assert_released(const struct test_controller *test)
{
    assert(!test->dma_live && !test->mapped && !test->region && !test->napi);
    assert(test->command == (PCI_COMMAND_IO | PCI_COMMAND_MEMORY));
    assert(!dev_get_drvdata(&test->pci.dev));
}

static void *dma_at(struct test_controller *test, dma_addr_t bus, size_t size)
{
    assert(bus > UINT32_MAX);
    for (size_t i = 0; i < ARRAY_SIZE(test->dma); ++i) {
        if (test->dma[i].bus != bus) continue;
        assert(test->dma[i].cpu && size <= test->dma[i].size);
        return test->dma[i].cpu;
    }
    assert(!"programmed DMA address has no backing allocation");
    return NULL;
}

static dma_addr_t ring_address(const struct test_controller *test, unsigned int low,
                               unsigned int high)
{
    return test->regs[low / 4] | ((u64)test->regs[high / 4] << 32);
}

static void probe_failures(struct test_controller *test, const struct pci_device_id *id)
{
    test->fail_map = true;
    assert(driver->probe(&test->pci, id) == -ENODEV);
    assert_released(test);
    test->fail_map = false;

    test->reset_stuck = true;
    assert(driver->probe(&test->pci, id) == -ENODEV);
    assert_released(test);
    test->reset_stuck = false;

    test->dma_limit = 100;
    assert(driver->probe(&test->pci, id) == -ENODEV);
    assert_released(test);
    test->dma_limit = RING_ALLOCATIONS;

    test->register_error = -EBUSY;
    assert(driver->probe(&test->pci, id) == -EBUSY);
    assert_released(test);
    test->register_error = 0;
    assert(!netdev_count);
}

static void check_transmit(struct test_controller *test, struct net_device *dev)
{
    size_t bytes = test->regs[E1000_REG_TDLEN / 4];
    assert(bytes == E1000_TX_COUNT * sizeof(struct tx_descriptor));
    struct tx_descriptor *ring = dma_at(test, ring_address(test, E1000_REG_TDBAL,
                                                           E1000_REG_TDBAH), bytes);
    for (unsigned int i = 0; i < E1000_TX_COUNT - 1; ++i) {
        struct sk_buff *skb = netdev_alloc_skb(dev, 64);
        memset(skb_put(skb, 64), (int)i, 64);
        assert(dev->netdev_ops->ndo_start_xmit(skb, dev) == NETDEV_TX_OK);
        assert(!skb_count && ring[i].length == 64 && ring[i].status == 0);
        const u8 *payload = dma_at(test, ring[i].addr, ring[i].length);
        assert(payload[63] == i);
    }
    assert(test->regs[E1000_REG_TDT / 4] == E1000_TX_COUNT - 1);
    struct sk_buff *retry = netdev_alloc_skb(dev, 64);
    memset(skb_put(retry, 64), 0x5a, 64);
    assert(dev->netdev_ops->ndo_start_xmit(retry, dev) == NETDEV_TX_BUSY);
    assert(skb_count == 1 && test->regs[E1000_REG_TDT / 4] == E1000_TX_COUNT - 1);
    ring[0].status = E1000_TX_STATUS_DD;
    assert(dev->netdev_ops->ndo_start_xmit(retry, dev) == NETDEV_TX_OK);
    assert(!skb_count && test->regs[E1000_REG_TDT / 4] == 0);
    assert(dev->stats.tx_packets == E1000_TX_COUNT && dev->stats.tx_bytes == 64 * E1000_TX_COUNT);
}

static void check_receive(struct test_controller *test, struct net_device *dev)
{
    size_t bytes = test->regs[E1000_REG_RDLEN / 4];
    assert(bytes == E1000_RX_COUNT * sizeof(struct rx_descriptor));
    struct rx_descriptor *ring = dma_at(test, ring_address(test, E1000_REG_RDBAL,
                                                           E1000_REG_RDBAH), bytes);
    ring[0].length = UINT16_MAX;
    ring[0].status = E1000_RX_STATUS_DD | E1000_RX_STATUS_EOP;
    assert(test->napi->poll(test->napi, 1) == 1 && dev->stats.rx_errors == 1);
    assert(test->received == 0 && test->regs[E1000_REG_RDT / 4] == 0);

    /* More than one complete ring, filled ahead of the poll. */
    unsigned int head = 1;
    for (unsigned int burst = 0; burst < 5; ++burst) {
        for (unsigned int i = 0; i < 64; ++i) {
            unsigned int index = (head + i) % E1000_RX_COUNT;
            assert(!ring[index].status);
            void *payload = dma_at(test, ring[index].addr, RX_FRAME_SIZE);
            memset(payload, (u8)(test->next_payload + i), RX_FRAME_SIZE);
            ring[index].length = RX_FRAME_SIZE;
            ring[index].status = E1000_RX_STATUS_DD | E1000_RX_STATUS_EOP;
        }
        test->fail_skb_alloc = true;
        assert(test->napi->poll(test->napi, 64) == 0 && (ring[head].status & E1000_RX_STATUS_DD));
        test->fail_skb_alloc = false;
        assert(test->napi->poll(test->napi, 64) == 64);
        head = (head + 64) % E1000_RX_COUNT;
        assert(test->regs[E1000_REG_RDT / 4] == (head + E1000_RX_COUNT - 1) % E1000_RX_COUNT);
        assert(test->napi->poll(test->napi, 64) == 0);
    }
    assert(!skb_count && test->received == 320 && dev->stats.rx_packets == 320);
    assert(dev->stats.rx_bytes == 320 * RX_FRAME_SIZE);
}

int main(void)
{
    assert(init_module() == 0 && driver && driver->id_table);
    const struct pci_device_id *id = driver->id_table;
    while (id->vendor && id->device != E1000_DEVICE_82545EM) ++id;
    assert(id->vendor == E1000_VENDOR_INTEL && id->device == E1000_DEVICE_82545EM);
    set_up(&primary, 0xfebc0000, 5ULL << 30, 0x06290c00);
    set_up(&secondary, 0xc000000000ULL, 8ULL << 30, 0x12345602);
    probe_failures(&primary, id);

    assert(driver->probe(&primary.pci, id) == 0);
    assert(driver->probe(&secondary.pci, id) == 0);
    struct net_device *a = pci_get_drvdata(&primary.pci);
    struct net_device *b = pci_get_drvdata(&secondary.pci);
    assert(a && b && a != b);
    assert(ring_address(&primary, E1000_REG_RDBAL, E1000_REG_RDBAH) !=
           ring_address(&secondary, E1000_REG_RDBAL, E1000_REG_RDBAH));
    assert(!memcmp(a->dev_addr, "\x00\x0c\x29\x06\x29\x97", ETH_ALEN));
    assert(!memcmp(b->dev_addr, "\x02\x56\x34\x12\x29\x97", ETH_ALEN));
    assert(primary.regs[E1000_REG_CTRL / 4] & E1000_CTRL_SLU);

    assert(a->ethtool_ops->get_link(a) && b->ethtool_ops->get_link(b));
    secondary.regs[E1000_REG_STATUS / 4] = 0;
    assert(b->ethtool_ops->get_link(b));
    ++ticks;
    assert(a->ethtool_ops->get_link(a) && !b->ethtool_ops->get_link(b));
    secondary.regs[E1000_REG_STATUS / 4] = E1000_STATUS_LINK;
    ++ticks;
    assert(b->ethtool_ops->get_link(b));

    check_transmit(&primary, a);
    check_receive(&primary, a);
    check_receive(&secondary, b);
    driver->remove(&secondary.pci);
    assert_released(&secondary);
    assert(primary.mapped && netdev_count == 1);

    primary.transactions_pending = true;
    driver->remove(&primary.pci);
    assert(!primary.mapped && !primary.region && !primary.napi && !netdev_count);
    assert(primary.pci.error_state == pci_channel_io_perm_failure);
    assert(primary.dma_live == RING_ALLOCATIONS && !(primary.command & PCI_COMMAND_MASTER));
    primary.transactions_pending = false;
    /* Only the fixture can now reclaim memory after emulating a device power cycle. */
    for (size_t i = 0; i < ARRAY_SIZE(primary.dma); ++i) {
        struct dma_buffer buf = primary.dma[i];
        dma_free_coherent(&primary.pci.dev, buf.size, buf.cpu, buf.bus);
    }
    assert_released(&primary);
    cleanup_module();
    assert(!driver);
    puts("PASS e1000 native PCI probe, DMA, NAPI, TX backpressure, and teardown");
    return 0;
}

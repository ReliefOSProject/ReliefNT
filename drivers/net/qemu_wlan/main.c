/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/driver_module.h>
#include <reliefnt/heap.h>
#include <reliefnt/net_device.h>
#include <reliefnt/pci.h>
#include <linux/errno.h>
#include "transport.h"

#define IVSHMEM_VENDOR 0x1af4u
#define IVSHMEM_DEVICE 0x1110u
#define IVSHMEM_BAR_INDEX 2u
#define PCI_COMMAND 0x04u
#define PCI_COMMAND_MEMORY 0x02u
#define PCI_BAR2 0x18u
#define PCI_BAR3 0x1cu

struct qemu_wlan_device {
    struct qemu_wlan_device *next;
    struct pci_device pci;
    struct qemu_wlan_region *region;
    uint64_t join_token, leave_token, association;
    uint16_t original_command;
    uint8_t mac[6];
};
static struct qemu_wlan_device *devices;

/** @brief Report the FullMAC provider's physical link state.
 * @param context Pinned device. @return Nonzero after a successful association.
 */
static int qemu_wlan_ready(void *context)
{
    return ((struct qemu_wlan_device *)context)->association != 0;
}

/** @brief Borrow an immutable station MAC.
 * @param context Pinned device. @return Device-owned six bytes.
 */
static const uint8_t *qemu_wlan_mac(void *context)
{
    return ((struct qemu_wlan_device *)context)->mac;
}

/** @brief Submit an Ethernet frame to the associated AP.
 * @param context Pinned device. @param frame Borrowed frame.
 * @param length Frame bytes. @return Zero or negative errno without waiting for the backend.
 */
static int qemu_wlan_send(void *context, const void *frame, uint32_t length)
{
    struct qemu_wlan_device *device = context;
    struct qemu_wlan_region *region = device->region;
    if (!device->association) return -LINUX_ENETDOWN;
    if (length < 14 || length > QEMU_WLAN_FRAME_BYTES) return -LINUX_EMSGSIZE;
    uint32_t position;
    if (!qemu_wlan_write_slot(&region->tx, &position)) return -LINUX_ENOBUFS;
    struct qemu_wlan_frame *slot = &region->transmit[position % QEMU_WLAN_RING_SLOTS];
    slot->association = device->association;
    slot->length = length;
    __builtin_memcpy(slot->data, frame, length);
    qemu_wlan_publish(&region->tx, position);
    return 0;
}

/** @brief Receive one frame for the current association.
 * @param context Pinned device. @param frame Writable output. @param capacity Output bytes.
 * @param out_length Receives the actual bytes. @return One, zero or negative errno.
 */
static int qemu_wlan_receive(void *context, void *frame, uint32_t capacity, uint32_t *out_length)
{
    struct qemu_wlan_device *device = context;
    struct qemu_wlan_region *region = device->region;
    uint32_t position;
    if (!qemu_wlan_read_slot(&region->rx, &position)) return 0;
    const struct qemu_wlan_frame *slot = &region->receive[position % QEMU_WLAN_RING_SLOTS];
    uint32_t length = slot->length;
    int rc = 1;
    if (!device->association || slot->association != device->association)
        rc = -LINUX_EBADMSG;
    else if (length < 14 || length > QEMU_WLAN_FRAME_BYTES || length > capacity)
        rc = -LINUX_EMSGSIZE;
    else {
        __builtin_memcpy(frame, slot->data, length);
        *out_length = length;
    }
    qemu_wlan_release(&region->rx, position);
    return rc;
}

/** @brief Copy the station's identity and actual link status into the NIC registry.
 * @param context Pinned device. @param out Writable identity.
 */
static void qemu_wlan_info(void *context, struct e1000_info *out)
{
    const struct qemu_wlan_device *device = context;
    *out = (struct e1000_info){
        .present = 1, .active = device->association != 0,
        .vendor_id = device->pci.vendor_id, .device_id = device->pci.device_id,
        .bus = device->pci.bus, .slot = device->pci.slot, .function = device->pci.function,
    };
    __builtin_memcpy(out->mac, device->mac, sizeof(out->mac));
}

/** @brief Publish an asynchronous station command to the FullMAC backend.
 * @param context Pinned device. @param request Borrowed bounded command.
 * @return Zero or negative errno on unsupported security policy or a full queue.
 */
static int qemu_wlan_submit(void *context, const struct net_wlan_request *request)
{
    struct qemu_wlan_device *device = context;
    struct qemu_wlan_region *region = device->region;
    const struct net_wlan_connect_security *security = &request->security;
    if (security->wpa_versions || security->pairwise_cipher || security->group_cipher ||
        security->akm_suite || security->mfp ||
        (security->flags & NET_WLAN_CONNECT_PRIVACY)) return -LINUX_EOPNOTSUPP;
    /* Standard supplicant adds Supported Operating Classes to open CONNECT.
     * This optional IE has no additional action in the virtual FullMAC AP.
     * Keep security and every other unsupported association IE rejected.
     */
    if (security->ie_length &&
        (security->ie_length < 4 || security->ies[0] != 59 ||
         security->ies[1] != security->ie_length - 2)) return -LINUX_EOPNOTSUPP;
    uint32_t position;
    if (!qemu_wlan_write_slot(&region->commands, &position)) return -LINUX_EBUSY;
    region->request[position % QEMU_WLAN_RING_SLOTS] = (struct qemu_wlan_request){
        .token = request->token, .command = request->command, .reason = request->reason,
        .reserved = request->reserved, .target = request->target,
    };
    if (request->command == NET_WLAN_CONNECT) device->join_token = request->token;
    if (request->command == NET_WLAN_DISCONNECT) {
        device->join_token = 0;
        device->leave_token = request->token;
    }
    qemu_wlan_publish(&region->commands, position);
    return 0;
}

/** @brief Dequeue a completion and refresh transport readiness for this instance.
 * @param context Pinned device. @param out Writable copied event. @return One or zero.
 */
static int qemu_wlan_poll(void *context, struct net_wlan_event *out)
{
    struct qemu_wlan_device *device = context;
    struct qemu_wlan_region *region = device->region;
    uint32_t position;
    if (!qemu_wlan_read_slot(&region->events, &position)) return 0;
    *out = region->event[position % QEMU_WLAN_RING_SLOTS];
    qemu_wlan_release(&region->events, position);
    if (out->type == NET_WLAN_CONNECT_RESULT && out->token == device->join_token) {
        device->association = out->status ? 0 : out->token;
        device->join_token = 0;
    } else if (out->type == NET_WLAN_LINK_LOST &&
               (out->token == device->association || out->token == device->leave_token)) {
        device->association = 0;
        device->leave_token = 0;
    }
    return 1;
}

static const struct reliefnt_netdev_ops data_ops = {
    RELIEFNT_NETDEV_OPS_VERSION, sizeof(data_ops), qemu_wlan_ready, qemu_wlan_mac,
    qemu_wlan_send, qemu_wlan_receive, qemu_wlan_info,
};
/** @brief Describe the virtual AP fixture's three 2.4 GHz channels.
 * @param context Pinned device, unused. @param out Writable capabilities.
 * @return Zero after copying the immutable radio capabilities.
 */
static int qemu_wlan_capabilities(void *context, struct net_wlan_capabilities *out)
{
    (void)context;
    *out = (struct net_wlan_capabilities){
        .count = 3, .channels = {{2412, 0}, {2437, 0}, {2462, 0}},
        .bitrates = {{10, 20, 55, 110, 60, 90, 120, 180, 240, 360, 480, 540}},
    };
    return 0;
}

static const struct reliefnt_wlan_ops station_ops = {
    .submit = qemu_wlan_submit, .poll = qemu_wlan_poll, .capabilities = qemu_wlan_capabilities,
};

/** @brief Map one assigned ivshmem BAR only if it presents the test protocol.
 * @param device Exclusive PCI function. @return Zero or a negative Linux errno.
 */
static int qemu_wlan_map(struct qemu_wlan_device *device)
{
    const struct pci_device *pci = &device->pci;
    uint32_t low = pci_config_read32(pci->bus, pci->slot, pci->function, PCI_BAR2);
    if ((low & 7u) != 4u) return -LINUX_ENODEV;
    uint32_t high = pci_config_read32(pci->bus, pci->slot, pci->function, PCI_BAR3);
    uint64_t base = ((uint64_t)high << 32) | (low & ~15u);
    if (!base) return -LINUX_ENODEV;
    struct qemu_wlan_region *region = pci_map_device_bar(pci, IVSHMEM_BAR_INDEX, base,
                                                        QEMU_WLAN_REGION_BYTES);
    if (!region) return -LINUX_ENODEV;
    uint16_t command = pci_config_read16(pci->bus, pci->slot, pci->function, PCI_COMMAND);
    pci_config_write16(pci->bus, pci->slot, pci->function, PCI_COMMAND, command | PCI_COMMAND_MEMORY);
    static const uint8_t empty[6];
    if (__atomic_load_n(&region->signature, __ATOMIC_ACQUIRE) != QEMU_WLAN_SIGNATURE ||
        region->version != QEMU_WLAN_VERSION || region->size != QEMU_WLAN_REGION_BYTES ||
        __atomic_load_n(&region->guest_online, __ATOMIC_RELAXED) ||
        (region->mac[0] & 1) || !__builtin_memcmp(region->mac, empty, sizeof(empty))) {
        pci_config_write16(pci->bus, pci->slot, pci->function, PCI_COMMAND, command);
        pci_unmap_mmio(region, QEMU_WLAN_REGION_BYTES);
        return -LINUX_ENODEV;
    }
    device->region = region;
    device->original_command = command;
    __builtin_memcpy(device->mac, region->mac, sizeof(device->mac));
    return 0;
}

/** @brief Retire one interface's mapping after its callbacks have drained.
 * @param device Unpublished or drained device.
 */
static void qemu_wlan_free(struct qemu_wlan_device *device)
{
    if (device->region) {
        __atomic_store_n(&device->region->guest_online, 0, __ATOMIC_RELEASE);
        const struct pci_device *pci = &device->pci;
        pci_config_write16(pci->bus, pci->slot, pci->function, PCI_COMMAND, device->original_command);
        pci_unmap_mmio(device->region, QEMU_WLAN_REGION_BYTES);
    }
    kernel_free(device);
}

/** @brief Register every identified virtual station through the network driver manager.
 * @param api Borrowed driver kernel API used for logging. @return Zero or negative errno.
 */
static int qemu_wlan_start(const struct reliefos_driver_kernel_api *api)
{
    for (uint32_t ordinal = 0; ; ++ordinal) {
        struct reliefos_driver_pci_device info;
        int rc = pci_enumerate(ordinal, &info);
        if (rc == -LINUX_ENODEV) break;
        if (rc) return rc;
        if (info.vendor_id != IVSHMEM_VENDOR || info.device_id != IVSHMEM_DEVICE) continue;
        struct qemu_wlan_device *device = kernel_malloc(sizeof(*device));
        if (!device) return -LINUX_ENOMEM;
        *device = (struct qemu_wlan_device){0};
        rc = pci_read_device(info.bus, info.slot, info.function, &device->pci);
        if (!rc) rc = qemu_wlan_map(device);
        uint32_t ifindex = 0;
        if (!rc) rc = driver_register_wlan_netdev(&data_ops, &station_ops, device, &ifindex);
        if (rc) {
            qemu_wlan_free(device);
            if (rc == -LINUX_ENODEV) continue;
            return rc;
        }
        device->next = devices;
        devices = device;
        __atomic_store_n(&device->region->guest_online, 1, __ATOMIC_RELEASE);
        api->console_log(CONSOLE_LOG_INFO, "[qemu-wlan] registered station ifindex=%u\n", ifindex);
    }
    return devices ? 0 : -LINUX_ENODEV;
}

/** @brief Release every provisioned station after manager admission closes. */
static void qemu_wlan_stop(void)
{
    while (devices) {
        struct qemu_wlan_device *device = devices;
        devices = device->next;
        qemu_wlan_free(device);
    }
}

static const struct reliefos_driver_module qemu_wlan_driver = {
    .magic = RELIEFOS_DRIVER_MODULE_MAGIC, .abi_version = RELIEFOS_DRIVER_ABI_VERSION,
    .struct_size = sizeof(qemu_wlan_driver), .kind = RELIEFOS_DRIVER_KIND_NETWORK,
    .name = "qemu-wlan", .version = 1, .init = qemu_wlan_start, .fini = qemu_wlan_stop,
};

/** @brief Admit the built-in QEMU WLAN driver under its real module owner.
 * @return Zero for successful registration or negative errno.
 */
static int qemu_wlan_register(void)
{
    return driver_module_register(&qemu_wlan_driver, THIS_MODULE);
}

/** @brief Module exit hook after the manager finishes station teardown. */
static void qemu_wlan_exit(void)
{
}

module_init(qemu_wlan_register);
module_exit(qemu_wlan_exit);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT QEMU ivshmem FullMAC Wi-Fi station");

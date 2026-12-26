/* SPDX-License-Identifier: Apache-2.0 */
#include "platform.h"
#include "protocol.h"
#include <reliefnt/net_device.h>
#include <reliefnt/time.h>
#include <reliefnt/workqueue.h>
#include <linux/errno.h>

/** @copydoc iwl9000_netdev_notify */
void iwl9000_netdev_notify(struct iwl9000_device *device)
{
    if (__atomic_load_n(&device->worker_live, __ATOMIC_ACQUIRE))
        (void)kernel_queue_work(device->work);
}

/** @brief Drain radio work outside IRQ/network callbacks with bounded reset retries.
 * @param work Retained owner-pinned work. @param argument Retained device.
 * Execution ownership is held once by the workqueue, and transport waits can
 * suspend it. A failed STOP retains every DMA lease. Three automatic reset
 * attempts are separated by one second. An administrative enable grants a
 * fresh bounded retry budget. Teardown closes requeue admission.
 */
static void netdev_work(struct kernel_work *work, void *argument)
{
    struct iwl9000_device *device = argument;
    if (!__atomic_load_n(&device->worker_live, __ATOMIC_ACQUIRE)) return;
    int rc = 0;
    uint64_t now = time_uptime_us();
    bool requested = __atomic_exchange_n(&device->recovery_requested, false, __ATOMIC_ACQ_REL);
    if (requested && device->recovering && device->recovery_attempts >= 3) {
        device->recovery_attempts = 0;
        device->recovery_at_us = now;
    }
    if (device->recovering) {
        if (device->recovery_attempts >= 3) return;
        if (now >= device->recovery_at_us) {
            ++device->recovery_attempts;
            rc = iwl9000_station_restart(&device->station, device->nvm_scratch,
                                           sizeof(device->nvm_scratch), device->aspm_l1);
            if (!rc) {
                device->recovering = false;
                device->recovery_attempts = 0;
                device->api->console_log(CONSOLE_LOG_INFO, "[iwl9000] ifindex=%u reset complete\n", device->ifindex);
            }
        }
    } else rc = iwl9000_station_service(&device->station);
    if (rc) {
        iwl9000_platform_diagnose(device, rc);
        device->api->console_log(CONSOLE_LOG_WARN,
            "[iwl9000] ifindex=%u phase=%u service=%d reset_attempt=%u\n",
            device->ifindex, device->radio.phase, rc, device->recovery_attempts);
        device->recovering = true;
        device->recovery_at_us = time_uptime_us() + 1000000;
    }
    uint64_t flags;
    kernel_spin_lock_irqsave(&device->station.lock, &flags);
    bool output = device->station.rx_count || device->station.event_count;
    kernel_spin_unlock_irqrestore(&device->station.lock, flags);
    if (output || rc) netdev_rx_notify(device->ifindex);
    if (!__atomic_load_n(&device->worker_live, __ATOMIC_ACQUIRE)) return;
    if (device->recovering && device->recovery_attempts >= 3) return;
    uint64_t delay = device->recovering ? RELIEFNT_TICK_HZ : (RELIEFNT_TICK_HZ + 99u) / 100u;
    (void)kernel_queue_delayed_work(work, delay ? delay : 1);
}

/** @brief Read carrier and start service after owner publication.
 * @param argument Pinned device. @return One for an associated station.
 */
static int netdev_ready(void *argument)
{
    struct iwl9000_device *device = argument;
    iwl9000_netdev_notify(device);
    return iwl9000_station_ready(&device->station);
}

/** @brief Borrow the immutable NVM MAC for the provider's retained lifetime.
 * @param argument Pinned device. @return Six device-owned bytes.
 */
static const uint8_t *iwl9000_provider_mac(void *argument)
{
    struct iwl9000_device *device = argument;
    return device->mac;
}

/** @brief Queue one copied Ethernet frame without waiting for firmware.
 * @param argument Pinned device. @param frame Borrowed bytes.
 * @param size Complete Ethernet bytes. @return Zero or a queue/validation errno.
 */
static int iwl9000_provider_send(void *argument, const void *frame, uint32_t size)
{
    struct iwl9000_device *device = argument;
    int rc = iwl9000_station_send(&device->station, frame, size);
    if (!rc) iwl9000_netdev_notify(device);
    return rc;
}

/** @brief Dequeue copied RX bytes without entering the transport.
 * @param argument Pinned device. @param frame Required output.
 * @param capacity Writable bytes. @param out_size Required length output.
 * @return One, zero or a queue/validation errno.
 */
static int netdev_receive(void *argument, void *frame, uint32_t capacity, uint32_t *out_size)
{
    struct iwl9000_device *device = argument;
    iwl9000_netdev_notify(device);
    return iwl9000_station_receive(&device->station, frame, capacity, out_size);
}

/** @brief Copy this PCI function's identity and current carrier.
 * @param argument Pinned device. @param out Required output.
 */
static void netdev_info(void *argument, struct e1000_info *out)
{
    struct iwl9000_device *device = argument;
    *out = (struct e1000_info){
        .present = 1, .active = iwl9000_station_ready(&device->station),
        .vendor_id = device->pci.vendor_id, .device_id = device->pci.device_id,
        .bus = device->pci.bus, .slot = device->pci.slot, .function = device->pci.function,
    };
    __builtin_memcpy(out->mac, device->mac, sizeof(out->mac));
    iwl9000_netdev_notify(device);
}

/** @brief Copy a user-authorized asynchronous station request into its mailbox.
 * @param argument Pinned device. @param request Required copied command.
 * @return Zero or validation/admission errno, without firmware waits.
 */
static int netdev_submit(void *argument, const struct net_wlan_request *request)
{
    struct iwl9000_device *device = argument;
    int rc = iwl9000_station_submit(&device->station, request);
    if (!rc) iwl9000_netdev_notify(device);
    return rc;
}

/** @brief Copy a generation-bound key operation without waiting for firmware.
 * @param argument Pinned device. @param request Borrowed key operation.
 * @return Zero on admission or negative errno. Queues the worker on success.
 */
static int iwl9000_provider_key(void *argument, const struct net_wlan_key_request *request)
{
    struct iwl9000_device *device = argument;
    int rc = iwl9000_station_key(&device->station, request);
    if (!rc) iwl9000_netdev_notify(device);
    return rc;
}

/** @brief Copy a pending SAE operation and queue its serialized station worker.
 * @param argument Pinned device. @param request Borrowed external-auth operation.
 * @return Zero or admission errno. Performs no firmware I/O or blocking wait.
 */
static int iwl9000_provider_auth(void *argument, const struct net_wlan_auth_request *request)
{
    struct iwl9000_device *device = argument;
    int rc = iwl9000_station_auth(&device->station, request);
    if (!rc) iwl9000_netdev_notify(device);
    return rc;
}

/** @brief Dequeue one copied control completion and keep radio work progressing.
 * @param argument Pinned device. @param out Required copied event.
 * @return One for a completion, zero if empty or a validation errno.
 */
static int iwl9000_provider_poll(void *argument, struct net_wlan_event *out)
{
    struct iwl9000_device *device = argument;
    iwl9000_netdev_notify(device);
    return iwl9000_station_poll(&device->station, out);
}

/** @brief Dequeue a completion and its atomic full beacon/probe IEs.
 * @param argument Pinned device. @param out Required event output.
 * @param ies Required off-stack IE output. @return Event count or validation errno.
 */
static int iwl9000_provider_poll_info(void *argument, struct net_wlan_event *out, struct net_wlan_ies *ies)
{
    struct iwl9000_device *device = argument;
    iwl9000_netdev_notify(device);
    return iwl9000_station_poll_info(&device->station, out, ies);
}

/** @brief Report immutable hardware channels and the bounded discovery deadline.
 * @param argument Pinned device. @param out Required capability output.
 * @return Zero or ENODEV for a missing hardware channel set. Current regulatory
 * admission is rechecked by the worker before scanning and transmission.
 */
static int netdev_capabilities(void *argument, struct net_wlan_capabilities *out)
{
    struct iwl9000_device *device = argument;
    *out = device->capabilities;
    iwl9000_netdev_notify(device);
    return out->count ? 0 : -ENODEV;
}

/** @brief Request another bounded recovery cycle after administrative re-enable.
 * @param argument Pinned device. Only its worker consumes the atomic request
 * and mutates reset attempts. Provider context performs no hardware I/O.
 */
static void iwl9000_provider_enable(void *argument)
{
    struct iwl9000_device *device = argument;
    __atomic_store_n(&device->recovery_requested, true, __ATOMIC_RELEASE);
    iwl9000_netdev_notify(device);
}

static const struct reliefnt_netdev_ops data_ops = {
    .version = RELIEFNT_NETDEV_OPS_VERSION, .struct_size = sizeof(data_ops),
    .is_ready = netdev_ready, .mac = iwl9000_provider_mac, .send = iwl9000_provider_send,
    .poll = netdev_receive, .get_info = netdev_info,
};
static const struct reliefnt_wlan_ops wlan_ops = {
    .submit = netdev_submit, .poll = iwl9000_provider_poll, .capabilities = netdev_capabilities,
    .poll_info = iwl9000_provider_poll_info,
    .enable = iwl9000_provider_enable,
    .key = iwl9000_provider_key,
    .auth = iwl9000_provider_auth,
};

/** @copydoc iwl9000_netdev_open */
int iwl9000_netdev_open(struct iwl9000_device *device, struct module *owner)
{
    if (device->work || device->ifindex || device->station.attached) return -EALREADY;
    __builtin_memcpy(device->mac, device->radio.nvm.mac, sizeof(device->mac));
    device->capabilities = (struct net_wlan_capabilities){
        .connect_timeout_ms = 30000,
        .security = iwl9000_firmware_key_version(&device->firmware) ? NET_WLAN_SECURITY_WPA2_PSK : 0,
        .bitrates = {
            {10, 20, 55, 110, 60, 90, 120, 180, 240, 360, 480, 540},
            {60, 90, 120, 180, 240, 360, 480, 540},
        },
    };
    if (device->capabilities.security && (device->firmware.flags & IWM_UCODE_TLV_FLAGS_MFP))
        device->capabilities.security |= NET_WLAN_SECURITY_PMF | NET_WLAN_SECURITY_SAE;
    for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i) {
        const struct iwl9000_nvm_channel *channel = &device->radio.nvm.channels[i];
        if (!channel->enabled) continue;
        unsigned index = device->capabilities.count++;
        device->capabilities.channels[index].frequency = channel->frequency;
        device->capabilities.channels[index].band = channel->number <= 14 ? 0 : 1;
    }
    int rc = iwl9000_station_initialize(&device->station, &device->radio,
                                         &device->transport, &device->firmware);
    if (!rc) rc = kernel_work_create(netdev_work, device, owner, &device->work);
    if (!rc) rc = driver_register_wlan_netdev(&data_ops, &wlan_ops, device, &device->ifindex);
    if (!rc) __atomic_store_n(&device->worker_live, true, __ATOMIC_RELEASE);
    return rc;
}

/** @copydoc iwl9000_netdev_close */
int iwl9000_netdev_close(struct iwl9000_device *device)
{
    __atomic_store_n(&device->worker_live, false, __ATOMIC_RELEASE);
    iwl9000_station_cancel(&device->station);
    iwl9000_transport_cancel(&device->transport);
    if (!device->work) return 0;
    int rc = kernel_work_destroy(device->work);
    if (!rc) device->work = NULL;
    return rc;
}

/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_PLATFORM_H
#define RELIEFNT_IWL9000_PLATFORM_H

#include "station.h"
#include <reliefnt/firmware.h>
#include <linux/pci.h>
#include <linux/etherdevice.h>
#include <linux/printk.h>
#include <linux/workqueue.h>

#define IWL9000_MMIO_BYTES 0x2000u

/** @brief One exact PCI function and its retained firmware/DMA/MMIO ownership. */
struct iwl9000_device {
    struct pci_dev *pdev;
    struct net_device *netdev;
    struct napi_struct napi;
    volatile uint8_t *registers;
    struct kernel_firmware firmware_file;
    struct iwl9000_firmware firmware;
    struct iwl9000_transport transport;
    struct iwl9000_radio radio;
    struct iwl9000_station station;
    struct delayed_work work;
    struct wireless_dev wdev;
    struct ieee80211_channel channels[IWL9000_NVM_CHANNELS];
    struct ieee80211_supported_band bands[2];
    uint8_t mac[6];
    uint8_t nvm_scratch[IWL9000_NVM_SECTION_MAX];
    uint32_t irq_handle;
    uint32_t recovery_attempts;
    unsigned long recovery_at;
    uint16_t original_command;
    bool command_saved, aspm_l1;
    bool worker_live, recovering, recovery_requested;
};

/** @brief Validate, map and initialize an exclusively owned AC 9462 function.
 * @param device Zeroed off-stack storage with a retained PCI function.
 * @return Zero after the firmware sequence or a negative errno. Caller owns
 * exclusive init admission and exactly one execution transaction. PCI decode
 * and mastering control are read back before MMIO or DMA admission. Allocation
 * and IRQ admission use the manager's initializing owner. Failure retains all
 * acquired state for platform_close, including an unconfirmed DMA STOP.
 */
int iwl9000_platform_open(struct iwl9000_device *device);

/** @brief Record retained initialization/recovery state before STOP clears it.
 * @param device Exclusively admitted device with a live console service.
 * @param error Negative initialization or service failure.
 * Logs PCI identity, upload progress, saved timeout registers, transport and
 * command geometry, NVM fields and RX headers.
 * Performs no MMIO, allocation or payload access, including after device removal.
 */
void iwl9000_platform_diagnose(const struct iwl9000_device *device, int error);

/** @brief Drain IRQ, prove STOP, then retire DMA, MMIO and firmware ownership.
 * @param device Exclusively admitted device with provider callbacks drained.
 * @return Zero after complete release or a negative errno retaining all DMA
 * and mappings that may still be device-visible. Caller owns one execution
 * transaction. PCI decode/control is restored with bus mastering disabled.
 * Device storage remains caller-owned and can be released only on success.
 */
int iwl9000_platform_close(struct iwl9000_device *device);

int iwl9000_register_wiphy(struct iwl9000_device *device);
void iwl9000_update_channels(struct iwl9000_device *device);

/** @brief Create an owner-pinned station worker and register its WLAN provider.
 * @param device Initialized runtime device under COMING/init admission.
 * @return Zero or a setup errno.
 * The first live provider callback/IRQ queues service. No COMING worker runs.
 */
int iwl9000_netdev_open(struct iwl9000_device *device);

/** @brief Close station/transport admission and destroy the owner worker.
 * @param device Drained provider after its IRQ lease has been synchronized.
 * @return Zero or cancellation errno retaining device storage. Called from
 * platform_close before STOP and DMA retirement, under one execution owner.
 */
int iwl9000_netdev_close(struct iwl9000_device *device);

/** @brief Hint the owner worker after a captured MSI or a provider request.
 * @param device Retained device. IRQ/task safe, no hardware work or allocation.
 */
void iwl9000_netdev_notify(struct iwl9000_device *device);

#endif

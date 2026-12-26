/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_RADIO_H
#define RELIEFNT_IWL9000_RADIO_H

#include "calibration.h"
#include "regulatory.h"
#include "scan.h"

/** @brief Last entered firmware initialization phase, retained on failure. */
enum iwl9000_radio_phase {
    IWL9000_RADIO_IDLE,
    IWL9000_RADIO_INIT_BOOT,
    IWL9000_RADIO_NVM,
    IWL9000_RADIO_CALIBRATION,
    IWL9000_RADIO_RESTART,
    IWL9000_RADIO_RUNTIME_BOOT,
    IWL9000_RADIO_RUNTIME_PHY,
    IWL9000_RADIO_RUNTIME_CONFIG,
    IWL9000_RADIO_REGULATORY,
    IWL9000_RADIO_SCAN_SETUP,
    IWL9000_RADIO_FIRMWARE_READY,
};

/** @brief Retained off-stack NVM and calibration for one serialized controller.
 * Firmware-ready describes the completed INIT/runtime firmware sequence.
 * Includes the auxiliary station and UMAC scan configuration. Association
 * contexts and the Ethernet data path follow it.
 */
struct iwl9000_radio {
    struct iwl9000_nvm nvm;
    struct iwl9000_phy_db database;
    struct iwl9000_regulatory regulatory;
    struct iwl9000_scan scan;
    enum iwl9000_radio_phase phase;
    int error;
};

/** @brief Boot INIT, read NVM, calibrate, stop, then configure runtime firmware.
 * @param radio Required off-stack retained result, overwritten after admission.
 * @param transport Exclusive allocated transport with DMA stopped.
 * @param firmware Immutable validated INIT/runtime images retained through resets.
 * @param scratch Required off-stack NVM read buffer.
 * @param capacity Scratch bytes, at least IWL9000_NVM_SECTION_MAX.
 * @param aspm_l1 Saved PCIe ASPM L1 bit.
 * @return Zero after runtime paging, PHY replay, Bluetooth coexistence and
 * supported SoC/DQA/thermal configuration, a checked current geographic
 * profile, auxiliary station and UMAC scan setup, otherwise a negative errno. Every
 * failure retains transport DMA until a successful explicit STOP. A failed
 * INIT STOP prevents runtime upload. The result never publishes a netdev.
 * All allocations occur before init admission closes, and subsequent calls
 * with the same retained firmware reuse the stopped DMA geometry.
 * The optional platform logger receives phase entries and boot-step results
 * in production builds, including each recovery attempt.
 */
int iwl9000_radio_initialize(struct iwl9000_radio *radio,
                              struct iwl9000_transport *transport,
                              const struct iwl9000_firmware *firmware,
                              void *scratch, uint32_t capacity, bool aspm_l1);

#endif

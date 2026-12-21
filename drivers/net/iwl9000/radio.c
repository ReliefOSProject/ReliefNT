/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/* Initialization ordering and firmware command ABI follow OpenBSD iwm and
 * Linux v6.12 iwlwifi under their BSD options. See LICENSE.iwm.
 */
#include "radio.h"
#include "transport_internal.h"

/** @brief Load one firmware image and admit its command and paging queues.
 * @param transport Exclusive stopped transport. @param firmware Retained metadata.
 * @param image INIT or runtime. @param aspm_l1 Saved PCIe link state.
 * @return Zero or a hardware, upload, scheduler or paging errno.
 * Emits production stage results through the optional platform callback.
 */
static int boot_image(struct iwl9000_transport *transport,
                       const struct iwl9000_firmware *firmware,
                       enum iwl9000_image_type image, bool aspm_l1)
{
    int rc = iwl9000_transport_prepare(transport, aspm_l1);
    iwl9000_trace(transport, "hardware-prepare", rc);
    if (!rc) {
        iwl9000_trace(transport, "firmware-boot", -EINPROGRESS);
        rc = iwl9000_transport_boot(transport, firmware, image);
        iwl9000_trace(transport, "firmware-boot", rc);
    }
    if (!rc) {
        rc = iwl9000_transport_start_commands(transport, firmware);
        iwl9000_trace(transport, "command-queue", rc);
    }
    if (!rc) {
        rc = iwl9000_transport_start_paging(transport);
        iwl9000_trace(transport, "paging", rc);
    }
    return rc;
}

/** @brief Apply AC 9462 runtime coexistence, integrated-SoC and queue settings.
 * @param transport Exclusive command-ready runtime transport.
 * @param firmware Retained feature metadata. @return Zero or command errno.
 */
static int runtime_configure(struct iwl9000_transport *transport,
                              const struct iwl9000_firmware *firmware)
{
    const struct iwm_bt_coex_cmd coexistence = {
        .mode = IWM_BT_COEX_WIFI, .enabled_modules = IWM_BT_COEX_HIGH_BAND_RET,
    };
    int rc = iwl9000_transport_command(transport, IWM_BT_CONFIG, 0, 0,
                                       &coexistence, sizeof(coexistence), NULL, 0, NULL);
    if (!rc && iwl9000_firmware_capability(firmware, IWM_UCODE_TLV_CAPA_SOC_LATENCY_SUPPORT)) {
        const struct iwm_soc_configuration_cmd soc = {.latency = 650};
        rc = iwl9000_transport_command(transport, IWM_SOC_CONFIGURATION_CMD, IWM_SYSTEM_GROUP, 0,
                                       &soc, sizeof(soc), NULL, 0, NULL);
    }
    if (!rc && iwl9000_firmware_capability(firmware, IWM_UCODE_TLV_CAPA_DQA_SUPPORT)) {
        const struct iwm_dqa_enable_cmd dqa = {.cmd_queue = transport->command_queue};
        rc = iwl9000_transport_command(transport, IWM_DQA_ENABLE_CMD, IWM_DATA_PATH_GROUP, 0,
                                       &dqa, sizeof(dqa), NULL, 0, NULL);
    }
    if (!rc && iwl9000_firmware_capability(firmware, IWM_UCODE_TLV_CAPA_CT_KILL_BY_FW)) {
        const struct iwm_temp_report_ths_cmd thermal = {0};
        rc = iwl9000_transport_command(transport, IWM_TEMP_REPORTING_THRESHOLDS_CMD, IWM_PHY_OPS_GROUP, 0,
                                       &thermal, sizeof(thermal), NULL, 0, NULL);
    }
    return rc;
}

/** @copydoc iwl9000_radio_initialize */
int iwl9000_radio_initialize(struct iwl9000_radio *radio,
                              struct iwl9000_transport *transport,
                              const struct iwl9000_firmware *firmware,
                              void *scratch, uint32_t capacity, bool aspm_l1)
{
    if (!radio || !transport || !transport->ops || !firmware || !scratch ||
        capacity < IWL9000_NVM_SECTION_MAX)
        return -EINVAL;
    if (transport->state != IWL9000_TRANSPORT_ALLOCATED || transport->dma_started) return -EBUSY;
    if (!firmware->images[IWL9000_IMAGE_INIT].count || !firmware->images[IWL9000_IMAGE_RUNTIME].count)
        return -ENOEXEC;
    iwl9000_scan_detach(&radio->scan, transport);
    __builtin_memset(radio, 0, sizeof(*radio));
    radio->phase = IWL9000_RADIO_INIT_BOOT;
    iwl9000_trace(transport, "init-boot", -EINPROGRESS);
    int rc = boot_image(transport, firmware, IWL9000_IMAGE_INIT, aspm_l1);
    if (!rc) {
        radio->phase = IWL9000_RADIO_NVM;
        iwl9000_trace(transport, "nvm", -EINPROGRESS);
        rc = iwl9000_nvm_load(transport, firmware, scratch, capacity, &radio->nvm);
    }
    if (!rc) {
        radio->phase = IWL9000_RADIO_CALIBRATION;
        iwl9000_trace(transport, "calibration", -EINPROGRESS);
        rc = iwl9000_calibrate(transport, firmware, &radio->nvm, &radio->database);
        iwl9000_trace(transport, "calibration", rc);
    }
    if (!rc) {
        radio->phase = IWL9000_RADIO_RESTART;
        iwl9000_trace(transport, "init-stop", -EINPROGRESS);
        rc = iwl9000_transport_stop(transport);
    }
    if (!rc) {
        radio->phase = IWL9000_RADIO_RUNTIME_BOOT;
        iwl9000_trace(transport, "runtime-boot", -EINPROGRESS);
        rc = boot_image(transport, firmware, IWL9000_IMAGE_RUNTIME, aspm_l1);
    }
    if (!rc) {
        radio->phase = IWL9000_RADIO_RUNTIME_PHY;
        iwl9000_trace(transport, "runtime-phy", -EINPROGRESS);
        rc = iwl9000_phy_runtime(transport, firmware, &radio->nvm, &radio->database);
    }
    if (!rc) {
        radio->phase = IWL9000_RADIO_RUNTIME_CONFIG;
        iwl9000_trace(transport, "runtime-config", -EINPROGRESS);
        rc = runtime_configure(transport, firmware);
    }
    if (!rc) {
        radio->phase = IWL9000_RADIO_REGULATORY;
        iwl9000_trace(transport, "regulatory", -EINPROGRESS);
        rc = iwl9000_regulatory_load(transport, firmware, &radio->nvm, &radio->regulatory);
    }
    if (!rc) {
        radio->phase = IWL9000_RADIO_SCAN_SETUP;
        iwl9000_trace(transport, "scan-setup", -EINPROGRESS);
        rc = iwl9000_scan_initialize(&radio->scan, transport, firmware, &radio->nvm, &radio->regulatory);
    }
    radio->error = rc;
    if (rc) {
        iwl9000_trace(transport, "radio-initialize", rc);
        return iwl9000_transport_fail(transport, rc);
    }
    radio->phase = IWL9000_RADIO_FIRMWARE_READY;
    iwl9000_trace(transport, "radio-initialize", 0);
    return 0;
}

/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_CALIBRATION_H
#define RELIEFNT_IWL9000_CALIBRATION_H

#include "nvm.h"

#define IWL9000_PHY_GROUPS 9u
#define IWL9000_PHY_ENTRIES (2u + 2u * IWL9000_PHY_GROUPS)
#define IWL9000_PHY_DATA_MAX (IWL9000_COMMAND_MAX - 4u)

/** @brief One copied PHY calibration payload with bounded replay size. */
struct iwl9000_phy_entry {
    uint16_t size;
    uint8_t data[IWL9000_PHY_DATA_MAX];
};

/** @brief Worker-owned calibration database retained across INIT/runtime reset.
 * Storage is caller-owned and must live off the kernel stack. CFG/NCH occupy
 * entries zero/one, followed by nine PAPD and nine TX power channel groups.
 */
struct iwl9000_phy_db {
    struct iwl9000_phy_entry entries[IWL9000_PHY_ENTRIES];
    uint32_t present;
    bool init_complete, ready;
};

/** @brief Trigger bounded INIT calibration and copy its checked notifications.
 * @param transport Command-ready INIT transport owned by its service worker.
 * @param firmware Retained parsed firmware including INIT calibration triggers.
 * @param nvm Checked radio limits selecting enabled TX antennas.
 * @param database Required off-stack writable database, cleared before starting.
 * @return Zero only after INIT_COMPLETE and required PHY sections, otherwise
 * a validation, protocol, timeout or transport errno. During this operation
 * unhandled notifications are forwarded to the previous consumer, which is
 * restored before return. Failure retains DMA and makes replay unavailable.
 */
int iwl9000_calibrate(struct iwl9000_transport *transport,
                       const struct iwl9000_firmware *firmware,
                       const struct iwl9000_nvm *nvm, struct iwl9000_phy_db *database);

/** @brief Replay a complete checked calibration database into runtime firmware.
 * @param transport Command-ready runtime transport with the same radio NVM.
 * @param database Immutable complete database retained through all commands.
 * @return Zero after all populated entries were acknowledged, ENODATA for an
 * incomplete database, or a command errno. Uses exclusive transport scratch
 * for command assembly. Never allocates or releases DMA.
 */
int iwl9000_phy_db_replay(struct iwl9000_transport *transport,
                         const struct iwl9000_phy_db *database);

/** @brief Apply the current image's antenna mask and firmware PHY triggers.
 * @param transport Exclusive command-ready INIT or runtime transport.
 * @param firmware Retained parsed firmware.
 * @param nvm Checked TX antenna limits. @param image Selected running image.
 * @return Zero after both commands or a validation/firmware/transport errno.
 */
int iwl9000_phy_configure(struct iwl9000_transport *transport,
                          const struct iwl9000_firmware *firmware,
                          const struct iwl9000_nvm *nvm, enum iwl9000_image_type image);

/** @brief Configure runtime antennas, replay PHY data, then start runtime PHY.
 * @param transport Exclusive command-ready runtime transport.
 * @param firmware Retained metadata. @param nvm Checked antenna limits.
 * @param database Complete INIT calibration retained through all commands.
 * @return Zero or a validation, PHY-database or command errno. Firmware command
 * ordering keeps antenna configuration ahead of PHY DB and PHY triggers last.
 */
int iwl9000_phy_runtime(struct iwl9000_transport *transport,
                         const struct iwl9000_firmware *firmware,
                         const struct iwl9000_nvm *nvm,
                         const struct iwl9000_phy_db *database);

#endif

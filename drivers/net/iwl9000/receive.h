/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_RECEIVE_H
#define RELIEFNT_IWL9000_RECEIVE_H

#include "regulatory.h"
#include <reliefnt/net_wlan.h>

#define IWL9000_BSS_IE_MAX 2304u

/** @brief Copied beacon/probe response with its complete information elements. */
struct iwl9000_bss {
    struct net_wlan_bss bss;
    uint64_t tsf;
    uint32_t system_time;
    uint16_t ie_size;
    uint8_t ies[IWL9000_BSS_IE_MAX];
};

/** @brief Decode an API-46 MQ beacon or probe response without retaining DMA.
 * @param profile Current checked channel permissions.
 * @param event Borrowed firmware notification with a bounded payload.
 * @param out Required off-stack copied result, cleared on every other outcome.
 * @return One for a complete BSS, zero for unrelated, disabled-channel or bad
 * CRC/overrun frames, or a negative validation/format errno. Checks the MQ
 * descriptor, management header, hardware padding/trailer, fixed fields and
 * every IE. SSIDs remain binary and the original security IEs remain intact.
 * Air-frame errors are drops at the caller and never fail the transport.
 */
int iwl9000_receive_bss(const struct iwl9000_regulatory *profile,
                         const struct iwl9000_notification *event, struct iwl9000_bss *out);

#endif

/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_PROTOCOL_H
#define RELIEFNT_IWL9000_PROTOCOL_H

#include <reliefnt/types.h>

/* OpenBSD's whitespace-normalized register/firmware definitions use these BSD spellings.
 * ReliefNT's only supported architecture is little-endian x86_64.
 */
typedef uint64_t bus_addr_t;
#define IEEE80211_NWID_LEN 32
#define ETHER_ADDR_LEN 6
#define __packed __attribute__((packed))
/** @brief IEEE 802.11 three-address management/data header used by firmware. */
struct ieee80211_frame {
    uint8_t frame_control[2], duration[2], address1[6], address2[6], address3[6], sequence[2];
};

/** @brief Read an unaligned little-endian word used by imported wire helpers.
 * @param pointer Four readable firmware bytes. @return Decoded host word.
 */
static inline uint32_t iwl9000_get_le32(const void *pointer)
{
    uint32_t value;
    __builtin_memcpy(&value, pointer, sizeof(value));
    return value;
}
#define le32_to_cpup(pointer) iwl9000_get_le32(pointer)
#ifndef htole32
#define htole32(value) ((uint32_t)(value))
#endif
#ifndef le32toh
#define le32toh(value) ((uint32_t)(value))
#endif

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "iwmreg.h"
#pragma GCC diagnostic pop

/* Hardware step encoding from OpenBSD if_iwmvar.h at the pinned revision. */
#define IWL9000_SILICON_C_STEP 2u
#define IWL9000_AUX_STA_ID 1u

/** @brief Linux v6.12 BSD-licensed SCAN_CONFIG_DB_CMD_API_S_2 layout. */
struct iwl9000_scan_config_v2 {
    uint32_t flags, tx_chains, rx_chains, legacy_rates;
    uint32_t out_of_channel_time[2], suspend_time[2];
    uint8_t dwell_active, dwell_passive, dwell_fragmented, dwell_extended;
    uint8_t mac_addr[6], bcast_sta_id, channel_flags;
    uint8_t channel_array[];
} __attribute__((packed));

#undef __packed
#undef IEEE80211_NWID_LEN
#undef ETHER_ADDR_LEN
#undef le32_to_cpup

#endif

/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_KEY_H
#define RELIEFNT_IWL9000_KEY_H

#include "context.h"

#define IWL9000_CIPHER_CCMP WLAN_CIPHER_SUITE_CCMP
#define IWL9000_CIPHER_AES_CMAC WLAN_CIPHER_SUITE_AES_CMAC
#define IWL9000_CCMP_HEADER_SIZE 8u
#define IWL9000_CCMP_MIC_SIZE 8u
#define IWL9000_CCMP_PN_MAX UINT64_C(0x0000ffffffffffff)
#define IWL9000_KEY_PAIRWISE_SLOT 4u
#define IWL9000_KEY_SLOTS 5u
#define IWL9000_KEY_RX_QUEUES 18u

enum iwl9000_key_operation {
    IWL9000_KEY_INSTALL = 1,
    IWL9000_KEY_REMOVE,
    IWL9000_KEY_DEFAULT,
    IWL9000_KEY_DEFAULT_MGMT,
};

struct iwl9000_key_request {
    enum iwl9000_key_operation operation;
    u32 cipher;
    u8 index, pairwise, key_length, sequence_length;
    u8 mode, default_types;
    u8 peer[6], sequence[6], key[32];
};

/** @brief Worker-owned CCMP key and replay state for one association.
 * Removed keys retain their counters until replacement or association teardown.
 * Reinstalling identical material preserves every counter and firmware state.
 * Queues 0..15 are QoS TIDs, 16 is non-QoS and 17 is protected management.
 */
struct iwl9000_key {
    uint64_t transmit_pn, receive_pn[IWL9000_KEY_RX_QUEUES];
    uint8_t bytes[16];
    bool known, installed;
};

/** @brief Per-association PTK and four GTK slots, serialized by the radio worker. */
struct iwl9000_keys {
    struct iwl9000_key slots[IWL9000_KEY_SLOTS];
    struct iwl9000_key management[2]; /* IGTK IDs four and five, software BIP. */
};

/** @brief Check supported CCMP/BIP-CMAC-128 key operations before programming firmware.
 * @param request Borrowed copied operation, nullable.
 * @return Zero or EINVAL/EOPNOTSUPP. Checks indices, key/sequence sizes and modes.
 */
int iwl9000_key_validate(const struct iwl9000_key_request *request);

/** @brief Install/remove CCMP after a firmware acknowledgement or update software IGTK.
 * @param keys Current association's worker-owned keys.
 * @param context Associated firmware AP, required and exclusive to the worker.
 * @param request Validated copied key operation, required.
 * @return Zero or negative errno. Uses distinct PTK/GTK firmware slots, checks
 * command versions and the returned status, and preserves PN/IPN on identical-key
 * reinstall. A transport error requires STOP before any further data traffic.
 * IGTK operations require negotiated PMF and retain both rotation slots.
 * The caller owns generation validation and erases its request after completion.
 */
int iwl9000_key_update(struct iwl9000_keys *keys, struct iwl9000_context *context,
                         const struct iwl9000_key_request *request);

/** @brief Prepend a CCMP IV and consume a fresh PN for an outgoing unicast MPDU.
 * @param key Installed worker-owned PTK, required.
 * @param frame Writable complete three-address data/management MPDU.
 * @param size Current bytes, updated after successful IV insertion.
 * @param capacity Writable frame bytes.
 * @return Zero or negative errno. Failure leaves frame and PN unchanged.
 * The transport receives key->bytes separately for hardware CCM encryption.
 * A later queue-full error may consume the PN, which is never reused.
 */
int iwl9000_ccmp_encapsulate(struct iwl9000_key *key, void *frame,
                              uint16_t *size, uint32_t capacity);

#endif

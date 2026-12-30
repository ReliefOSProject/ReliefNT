/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_PMF_H
#define RELIEFNT_IWL9000_PMF_H

#include "key.h"
#include "mlme.h"

#define IWL9000_SA_QUERY_RETRY_US (201u * 1024u)
#define IWL9000_SA_QUERY_TIMEOUT_US (1000u * 1024u)
#define IWL9000_SA_QUERY_IDS 5u

/** @brief Worker-owned bounded SA Query state.
 * No borrowed firmware frame escapes receive. Lifecycle teardown clears all
 * state with its association. Incoming requests reserve one response slot.
 */
struct iwl9000_pmf {
    uint64_t started_us, next_us;
    uint16_t transactions[IWL9000_SA_QUERY_IDS], response;
    uint8_t count;
    bool requested, active, response_pending;
};

/** @brief Authenticate robust management frames before changing association state.
 * @param pmf Exclusive off-stack association state.
 * @param keys Installed PTK and software IGTK slots.
 * @param mac Station address. @param peer PMF-negotiated AP identity/channel.
 * @param event Borrowed firmware notification. @param out Required MLME result.
 * @return One for an authenticated disconnect, zero for unrelated/consumed
 * frames, or a drop errno. Checks CCM status and management PN or software
 * BIP-CMAC-128 and IPN. Unprotected class-two/three disconnects request SA Query.
 * Receive never issues commands, waits, or changes carrier directly.
 */
int iwl9000_pmf_receive(struct iwl9000_pmf *pmf, struct iwl9000_keys *keys,
                          const uint8_t mac[6], const struct iwl9000_peer *peer,
                          const struct iwl9000_notification *event,
                          struct iwl9000_mlme_response *out);

/** @brief Send protected SA Query requests/responses with bounded retries.
 * @param pmf Exclusive association state. @param keys Installed worker-owned PTK.
 * @param context Associated firmware context. @param now_us Monotonic time.
 * @param tx_allowed Whether the radio has returned from any off-channel scan.
 * @return Zero while idle/pending, ETIMEDOUT for a failed SA Query, or a fatal
 * transport errno. Queue-full and unseeded randomness are retried within the
 * original timeout. Fresh CCMP PNs are consumed for every transmission attempt.
 */
int iwl9000_pmf_service(struct iwl9000_pmf *pmf, struct iwl9000_keys *keys,
                          struct iwl9000_context *context, uint64_t now_us,
                          bool tx_allowed);

#endif

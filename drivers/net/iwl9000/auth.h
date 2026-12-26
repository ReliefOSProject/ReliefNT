/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_AUTH_H
#define RELIEFNT_IWL9000_AUTH_H

#include "context.h"

/** @brief Check an unfragmented SAE authentication MPDU and its peer identities.
 * @param mac Station address. @param peer Selected AP.
 * @param frame Complete borrowed MPDU. @param size Exact bytes.
 * @param receive Whether the station is the recipient.
 * @return Zero or EINVAL/EBADMSG/EACCES. SAE bodies remain owned by userspace.
 */
int iwl9000_auth_validate(const uint8_t mac[6], const struct iwl9000_peer *peer,
                            const uint8_t *frame, uint32_t size, bool receive);

/** @brief Copy a checked firmware SAE authentication frame with DMA padding removed.
 * @param mac Station address. @param peer Selected AP/channel.
 * @param event Borrowed MQ notification. @param output Writable frame storage.
 * @param capacity Storage bytes. @param size Required result, zero when filtered.
 * @return One frame, zero unrelated/invalid CRC, or a drop errno.
 */
int iwl9000_auth_receive(const uint8_t mac[6], const struct iwl9000_peer *peer,
                           const struct iwl9000_notification *event, uint8_t *output,
                           uint32_t capacity, uint32_t *size);

#endif

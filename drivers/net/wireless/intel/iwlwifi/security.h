/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_SECURITY_H
#define RELIEFNT_IWL9000_SECURITY_H

#include "context.h"
#include <linux/nl80211.h>

#define IWL9000_WPA_VERSION_2 NL80211_WPA_VERSION_2
#define IWL9000_AKM_PSK WLAN_AKM_SUITE_PSK
#define IWL9000_AKM_SAE WLAN_AKM_SUITE_SAE

/** @brief Validate the supported CONNECT policy and its complete association IEs.
 * @param security Borrowed policy with host-order Linux suite selectors.
 * @return Zero or EINVAL/EBADMSG/EOPNOTSUPP. Accepts open or PSK/SAE/CCMP
 * associations with disabled, optional or required BIP-CMAC-128 PMF.
 * Checks all IE boundaries, unique RSN and agreement between the
 * selected suites and RSN. Generated SSID/rate and unsupported PHY IEs are refused.
 */
int iwl9000_security_validate(const struct iwl9000_connect_security *security);

/** @brief Match a discovered AP against a previously validated CONNECT policy.
 * @param security Validated requested policy. @param bss Complete copied AP IEs.
 * @return Zero for a compatible infrastructure security policy, otherwise
 * EACCES/EBADMSG. Secure joins require CCMP and the selected PSK/SAE AKM.
 */
int iwl9000_security_match(const struct iwl9000_connect_security *security,
                            const struct iwl9000_bss *bss);

/** @brief Resolve negotiated PMF after successful policy/AP matching.
 * @param security Validated CONNECT policy. @param bss Compatible checked AP.
 * @return True when both station policy and AP advertise PMF support.
 */
bool iwl9000_security_mfp(const struct iwl9000_connect_security *security,
                           const struct iwl9000_bss *bss);

/** @brief Insert the userspace-authenticated SAE PMKID into the association RSN.
 * @param security Owned, validated SAE policy, changed only after all bounds checks.
 * @param pmkid Sixteen public PMK identifier bytes supplied by the authenticator.
 * @return Zero or EINVAL/EMSGSIZE. Replaces an existing PMKID list and preserves
 * the management cipher and every following IE. Performs no key derivation.
 */
int iwl9000_security_pmkid(struct iwl9000_connect_security *security, const uint8_t pmkid[16]);

#endif

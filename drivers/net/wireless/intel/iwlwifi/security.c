/* SPDX-License-Identifier: Apache-2.0 */
#include "security.h"
#include "key.h"
#include <linux/nl80211.h>
#include <linux/errno.h>

#define RSN_CAP_MFPR (1u << 6)
#define RSN_CAP_MFPC (1u << 7)
#define RSN_CAP_SPP_AMSDU_REQUIRED (1u << 11)

/** @brief A bounded RSN summary for the currently supported suites. */
struct security_rsn {
    uint32_t group, management;
    uint16_t pairwise_count, akm_count, capabilities;
    bool ccmp, psk, sae, present;
};

/** @brief Load a wire-order 16-bit count without alignment requirements.
 * @param bytes Two readable bytes. @return Host-order count.
 */
static uint16_t security_le16(const uint8_t *bytes)
{
    return (uint16_t)bytes[0] | (uint16_t)bytes[1] << 8;
}

/** @brief Load an RSN suite selector in the Linux host-order representation.
 * @param bytes Four readable bytes. @return Host-order selector.
 */
static uint32_t security_suite(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 |
           (uint32_t)bytes[2] << 8 | bytes[3];
}

/** @brief Parse RSN version, mandatory suite lists and bounded optional fields.
 * @param bytes RSN body. @param size Exact bytes. @param out Cleared summary.
 * @return Zero or EBADMSG, without reading past any count-delimited list.
 */
static int security_rsn_parse(const uint8_t *bytes, unsigned size, struct security_rsn *out)
{
    if (size < 8 || security_le16(bytes) != 1) return -EBADMSG;
    out->group = security_suite(bytes + 2);
    out->management = IWL9000_CIPHER_AES_CMAC;
    unsigned count = security_le16(bytes + 6), offset = 8;
    if (!count || count > (size - offset) / 4) return -EBADMSG;
    out->pairwise_count = count;
    for (unsigned i = 0; i < count; ++i, offset += 4)
        if (security_suite(bytes + offset) == IWL9000_CIPHER_CCMP) out->ccmp = true;
    if (size - offset < 2) return -EBADMSG;
    count = security_le16(bytes + offset);
    offset += 2;
    if (!count || count > (size - offset) / 4) return -EBADMSG;
    out->akm_count = count;
    for (unsigned i = 0; i < count; ++i, offset += 4) {
        if (security_suite(bytes + offset) == IWL9000_AKM_PSK) out->psk = true;
        if (security_suite(bytes + offset) == IWL9000_AKM_SAE) out->sae = true;
    }
    if (offset == size) return 0;
    if (size - offset < 2) return -EBADMSG;
    out->capabilities = security_le16(bytes + offset);
    offset += 2;
    if ((out->capabilities & RSN_CAP_MFPR) && !(out->capabilities & RSN_CAP_MFPC))
        return -EBADMSG;
    if (offset == size) return 0;
    if (size - offset < 2) return -EBADMSG;
    count = security_le16(bytes + offset);
    offset += 2;
    if (count > (size - offset) / 16) return -EBADMSG;
    offset += count * 16;
    if (offset == size) return 0;
    if (size - offset != 4 || !(out->capabilities & RSN_CAP_MFPC)) return -EBADMSG;
    out->management = security_suite(bytes + offset);
    return 0;
}

/** @brief Walk every IE and find a unique complete RSN element.
 * @param ies Complete borrowed IE chain. @param size Exact bytes.
 * @param association Whether these are user-provided association extensions.
 * @param out Required summary, zeroed before parsing. @return Zero or an errno.
 */
static int security_information(const uint8_t *ies, unsigned size, bool association,
                                  struct security_rsn *out)
{
    *out = (struct security_rsn){0};
    for (unsigned offset = 0; offset < size;) {
        if (size - offset < 2 || ies[offset + 1] > size - offset - 2) return -EBADMSG;
        unsigned length = ies[offset + 1], type = ies[offset];
        const uint8_t *body = ies + offset + 2;
        if (type == 48) {
            if (out->present) return -EBADMSG;
            int rc = security_rsn_parse(body, length, out);
            if (rc) return rc;
            out->present = true;
        } else if (association) {
            if (type == 0 || type == 1 || type == 5 || type == 42 || type == 45 ||
                type == 50 || type == 61 || type == 191 || type == 192 || type == 255)
                return -EOPNOTSUPP;
            if (type == 221 && length >= 4 && !__builtin_memcmp(body, "\x00\x50\xf2\x01", 4))
                return -EOPNOTSUPP;
        }
        offset += length + 2;
    }
    return 0;
}

/** @copydoc iwl9000_security_validate */
int iwl9000_security_validate(const struct iwl9000_connect_security *security)
{
    if (!security || security->ie_length > IWL9000_ASSOC_IE_MAX ||
        security->flags & ~(IWL9000_CONNECT_PRIVACY | IWL9000_CONNECT_CONTROL_PORT_NO_ENCRYPT |
                            IWL9000_CONNECT_EXTERNAL_AUTH))
        return -EINVAL;
    bool sae = security->akm_suite == IWL9000_AKM_SAE;
    if (sae) {
        if (security->auth_type != NL80211_AUTHTYPE_SAE || !security->mfp ||
            !(security->flags & IWL9000_CONNECT_EXTERNAL_AUTH)) return -EOPNOTSUPP;
    } else if (security->auth_type != NL80211_AUTHTYPE_OPEN_SYSTEM &&
               security->auth_type != NL80211_AUTHTYPE_AUTOMATIC) return -EOPNOTSUPP;
    struct security_rsn rsn;
    int rc = security_information(security->ies, security->ie_length, true, &rsn);
    if (rc) return rc;
    if (!security->wpa_versions) {
        if (rsn.present || security->pairwise_cipher || security->group_cipher ||
            security->akm_suite || security->mfp ||
            (security->flags & (IWL9000_CONNECT_PRIVACY | IWL9000_CONNECT_EXTERNAL_AUTH)))
            return -EOPNOTSUPP;
        return 0;
    }
    if (security->wpa_versions != IWL9000_WPA_VERSION_2 ||
        security->pairwise_cipher != IWL9000_CIPHER_CCMP ||
        security->group_cipher != IWL9000_CIPHER_CCMP || (!sae && security->akm_suite != IWL9000_AKM_PSK) ||
        security->mfp > 2 || (rsn.capabilities & RSN_CAP_SPP_AMSDU_REQUIRED))
        return -EOPNOTSUPP;
    if (!!security->mfp != !!(rsn.capabilities & RSN_CAP_MFPC)) return -EINVAL;
    if ((security->mfp == 1) != !!(rsn.capabilities & RSN_CAP_MFPR)) return -EINVAL;
    if (security->mfp && rsn.management != IWL9000_CIPHER_AES_CMAC) return -EOPNOTSUPP;
    return rsn.present && rsn.group == IWL9000_CIPHER_CCMP && rsn.ccmp && (sae ? rsn.sae : rsn.psk) &&
           rsn.pairwise_count == 1 && rsn.akm_count == 1 ? 0 : -EINVAL;
}

/** @copydoc iwl9000_security_match */
int iwl9000_security_match(const struct iwl9000_connect_security *security,
                            const struct iwl9000_bss *bss)
{
    if (!security || !bss || bss->ie_size > sizeof(bss->ies)) return -EINVAL;
    struct security_rsn rsn;
    int rc = security_information(bss->ies, bss->ie_size, false, &rsn);
    if (rc) return rc;
    bool privacy = bss->bss.capability & 0x10u;
    if (!security->wpa_versions) return !privacy && !rsn.present ? 0 : -EACCES;
    bool sae = security->akm_suite == IWL9000_AKM_SAE;
    if (!privacy || !rsn.present || rsn.group != IWL9000_CIPHER_CCMP || !rsn.ccmp ||
        !(sae ? rsn.sae : rsn.psk) ||
        (rsn.capabilities & RSN_CAP_SPP_AMSDU_REQUIRED)) return -EACCES;
    bool capable = rsn.capabilities & RSN_CAP_MFPC;
    if (((security->mfp == 1 || sae) && !capable) ||
        (!security->mfp && (rsn.capabilities & RSN_CAP_MFPR))) return -EACCES;
    return security->mfp && capable && rsn.management != IWL9000_CIPHER_AES_CMAC ? -EACCES : 0;
}

/** @copydoc iwl9000_security_mfp */
bool iwl9000_security_mfp(const struct iwl9000_connect_security *security,
                           const struct iwl9000_bss *bss)
{
    if (!security || !security->mfp || !bss || bss->ie_size > sizeof(bss->ies)) return false;
    struct security_rsn rsn;
    return !security_information(bss->ies, bss->ie_size, false, &rsn) &&
           rsn.present && (rsn.capabilities & RSN_CAP_MFPC);
}

/** @copydoc iwl9000_security_pmkid */
int iwl9000_security_pmkid(struct iwl9000_connect_security *security, const uint8_t pmkid[16])
{
    if (!security || !pmkid || security->akm_suite != IWL9000_AKM_SAE ||
        iwl9000_security_validate(security)) return -EINVAL;
    unsigned ie = 0;
    while (ie < security->ie_length && security->ies[ie] != 48)
        ie += 2u + security->ies[ie + 1];
    if (ie == security->ie_length) return -EINVAL;
    uint8_t *body = security->ies + ie + 2;
    unsigned length = security->ies[ie + 1];
    unsigned offset = 8u + 4u * security_le16(body + 6);
    offset += 2u + 4u * security_le16(body + offset);
    offset += 2; /* Validated SAE policy includes the PMF capabilities. */
    unsigned previous = offset == length ? 0 : 2u + 16u * security_le16(body + offset);
    unsigned new_length = length - previous + 18;
    unsigned new_total = security->ie_length - previous + 18;
    if (new_length > UINT8_MAX || new_total > IWL9000_ASSOC_IE_MAX) return -EMSGSIZE;
    unsigned tail = ie + 2 + offset + previous;
    __builtin_memmove(body + offset + 18, security->ies + tail, security->ie_length - tail);
    body[offset] = 1;
    body[offset + 1] = 0;
    __builtin_memcpy(body + offset + 2, pmkid, 16);
    security->ies[ie + 1] = (uint8_t)new_length;
    security->ie_length = (uint16_t)new_total;
    return 0;
}

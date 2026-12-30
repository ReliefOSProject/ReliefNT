/* SPDX-License-Identifier: Apache-2.0 */
#include "core.h"

bool ieee80211_operating_class_to_band(u8 operating_class, enum nl80211_band *band)
{
    if (operating_class >= 81 && operating_class <= 84) *band = NL80211_BAND_2GHZ;
    else if (operating_class == 112 || (operating_class >= 115 && operating_class <= 130))
        *band = NL80211_BAND_5GHZ;
    else if ((operating_class >= 131 && operating_class <= 135) || operating_class == 137)
        *band = NL80211_BAND_6GHZ;
    else if (operating_class == 180) *band = NL80211_BAND_60GHZ;
    else return false;
    return true;
}
EXPORT_SYMBOL(ieee80211_operating_class_to_band);

u32 ieee80211_channel_to_freq_khz(int chan, enum nl80211_band band)
{
    if (chan < 1) return 0;
    u32 channel = chan;
    switch (band) {
    case NL80211_BAND_LC:
    case NL80211_BAND_2GHZ:
        if (channel > 14) return 0;
        return MHZ_TO_KHZ(channel == 14 ? 2484 : 2407 + 5 * channel);
    case NL80211_BAND_5GHZ:
        return MHZ_TO_KHZ(5 * channel + (channel >= 182 && channel <= 196 ? 4000 : 5000));
    case NL80211_BAND_6GHZ:
        if (channel > 233) return 0;
        return MHZ_TO_KHZ(channel == 2 ? 5935 : 5950 + 5 * channel);
    case NL80211_BAND_60GHZ:
        return channel > 6 ? 0 : MHZ_TO_KHZ(56160 + channel * 2160);
    case NL80211_BAND_S1GHZ:
        return 902000 + 500 * channel;
    default:
        return 0;
    }
}
EXPORT_SYMBOL(ieee80211_channel_to_freq_khz);

int ieee80211_freq_khz_to_channel(u32 freq)
{
    u32 mhz = KHZ_TO_MHZ(freq);
    if (mhz == 2484) return 14;
    if (mhz == 5935) return 2;
    if (mhz < 2484) return (mhz - 2407) / 5;
    if (mhz <= 4980 && mhz >= 4910) return (mhz - 4000) / 5;
    if (mhz < 5925) return (mhz - 5000) / 5;
    if (mhz <= 45000) return (mhz - 5950) / 5;
    return mhz < 58320 || mhz > 70200 ? 0 : (mhz - 56160) / 2160;
}
EXPORT_SYMBOL(ieee80211_freq_khz_to_channel);

struct ieee80211_channel *ieee80211_get_channel_khz(struct wiphy *wiphy, u32 freq)
{
    for (int i = 0; i < NUM_NL80211_BANDS; ++i) {
        struct ieee80211_supported_band *band = wiphy->bands[i];
        if (!band) continue;
        for (int j = 0; j < band->n_channels; ++j) {
            struct ieee80211_channel *channel = &band->channels[j];
            if (MHZ_TO_KHZ(channel->center_freq) + channel->freq_offset == freq)
                return channel;
        }
    }
    return NULL;
}
EXPORT_SYMBOL(ieee80211_get_channel_khz);

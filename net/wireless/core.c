/* SPDX-License-Identifier: Apache-2.0 */
#include "core.h"

static LIST_HEAD(cfg80211_rdev_list);
static atomic_t wiphy_counter = ATOMIC_INIT(0);

static void wiphy_release(struct device *dev)
{
    struct wiphy *wiphy = container_of(dev, struct wiphy, dev);
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
    mutex_destroy(&wiphy->mtx);
    kfree(rdev->allocation);
}

static void wiphy_set_name(struct cfg80211_registered_device *rdev, const char *name)
{
    unsigned int id = rdev->wiphy_idx;
    char number[11];
    unsigned int count = 0;
    do {
        number[count++] = '0' + id % 10;
        id /= 10;
    } while (id);
    memcpy(rdev->name, "phy", 3);
    for (unsigned i = 0; i < count; i++) rdev->name[3 + i] = number[count - 1 - i];
    if (!name || !*name || strlen(name) > NL80211_WIPHY_NAME_MAXLEN ||
        strchr(name, '/')) return;
    /* Other canonical phyN names belong to the corresponding index. */
    if (!strncmp(name, "phy", 3) && name[3] && (name[3] != '0' || !name[4])) {
        const char *p = name + 3;
        while (*p >= '0' && *p <= '9') ++p;
        if (!*p) return;
    }
    struct cfg80211_registered_device *other;
    list_for_each_entry(other, &cfg80211_rdev_list, list)
        if (!strcmp(other->name, name)) return;
    strscpy(rdev->name, name);
}

struct wiphy *wiphy_new_nm(const struct cfg80211_ops *ops, int sizeof_priv, const char *name)
{
    if (!ops || sizeof_priv < 0) return NULL;
    /* wiphy_priv is NETDEV_ALIGN-aligned even on a 16-byte slab boundary. */
    size_t size = sizeof(struct cfg80211_registered_device) + (size_t)sizeof_priv;
    void *allocation = kzalloc(size + NETDEV_ALIGN - 1, GFP_KERNEL);
    if (!allocation) return NULL;
    struct cfg80211_registered_device *rdev =
        (void *)(((uintptr_t)allocation + NETDEV_ALIGN - 1) & ~(uintptr_t)(NETDEV_ALIGN - 1));
    rdev->allocation = allocation;
    rdev->ops = ops;
    int id = atomic_inc_return(&wiphy_counter);
    if (id <= 0) {
        atomic_dec(&wiphy_counter);
        kfree(allocation);
        return NULL;
    }
    rdev->wiphy_idx = id - 1;
    wiphy_set_name(rdev, name);
    INIT_LIST_HEAD(&rdev->list);
    INIT_LIST_HEAD(&rdev->bss_list);
    spin_lock_init(&rdev->bss_lock);
    struct wiphy *wiphy = &rdev->wiphy;
    mutex_init(&wiphy->mtx);
    INIT_LIST_HEAD(&wiphy->wdev_list);
    wiphy->retry_short = 7;
    wiphy->retry_long = 4;
    wiphy->frag_threshold = wiphy->rts_threshold = UINT32_MAX;
    wiphy->dev.release = wiphy_release;
    wiphy->dev.init_name = rdev->name;
    device_initialize(&wiphy->dev);
    return wiphy;
}
EXPORT_SYMBOL(wiphy_new_nm);

int wiphy_register(struct wiphy *wiphy)
{
    if (!wiphy) return -EINVAL;
    if (wiphy->registered) return -EALREADY;
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
    if (!wiphy->interface_modes || wiphy->bss_priv_size < 0 ||
        wiphy->n_cipher_suites < 0 || (wiphy->n_cipher_suites && !wiphy->cipher_suites) ||
        wiphy->n_akm_suites < 0 || (wiphy->n_akm_suites && !wiphy->akm_suites)) return -EINVAL;
    if (!wiphy->max_num_akm_suites) wiphy->max_num_akm_suites = NL80211_MAX_NR_AKM_SUITES;
    if (wiphy->max_num_akm_suites < NL80211_MAX_NR_AKM_SUITES ||
        wiphy->max_num_akm_suites > CFG80211_MAX_NUM_AKM_SUITES) return -EINVAL;

    bool have_band = false;
    for (int i = 0; i < NUM_NL80211_BANDS; i++) {
        struct ieee80211_supported_band *band = wiphy->bands[i];
        if (!band) continue;
        if (!band->channels || band->n_channels <= 0 || band->n_bitrates < 0 ||
            band->n_bitrates > 32 || (band->n_bitrates && !band->bitrates) ||
            (!band->n_bitrates && i != NL80211_BAND_60GHZ && i != NL80211_BAND_S1GHZ))
            return -EINVAL;
        band->band = i;
        for (int j = 0; j < band->n_channels; ++j) {
            struct ieee80211_channel *channel = &band->channels[j];
            if (!channel->center_freq) return -EINVAL;
            channel->band = i;
            channel->orig_flags = channel->flags;
            channel->orig_mag = channel->max_antenna_gain;
            channel->orig_mpwr = channel->max_power;
        }
        have_band = true;
    }
    if (!have_band) return -EINVAL;
    wiphy->features |= NL80211_FEATURE_SCAN_FLUSH;
    struct cfg80211_registered_device *other;
    list_for_each_entry(other, &cfg80211_rdev_list, list)
        if (!strcmp(other->name, rdev->name)) return -EEXIST;
    int rc = device_add(&wiphy->dev);
    if (rc) return rc;
    list_add_tail(&rdev->list, &cfg80211_rdev_list);
    wiphy->registered = true;
    return 0;
}
EXPORT_SYMBOL(wiphy_register);

void wiphy_unregister(struct wiphy *wiphy)
{
    if (!wiphy || !wiphy->registered || !list_empty(&wiphy->wdev_list)) return;
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
    wiphy->registered = false;
    list_del_init(&rdev->list);
    cfg80211_clear_scan(rdev);
    cfg80211_bss_free(rdev);
    device_del(&wiphy->dev);
}
EXPORT_SYMBOL(wiphy_unregister);

void wiphy_free(struct wiphy *wiphy)
{
    if (wiphy && !wiphy->registered) put_device(&wiphy->dev);
}
EXPORT_SYMBOL(wiphy_free);

int cfg80211_register_wdev(struct wireless_dev *wdev, struct net_device *dev)
{
    struct wiphy *wiphy = wdev->wiphy;
    if (!wiphy || !wiphy->registered || wdev->registered ||
        wdev->iftype != NL80211_IFTYPE_STATION ||
        !(wiphy->interface_modes & BIT(wdev->iftype)) ||
        (wdev->netdev && wdev->netdev != dev)) return -EINVAL;
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
    if (rdev->wdev_id == UINT32_MAX) return -EOVERFLOW;
    struct cfg80211_conn *conn = kzalloc(sizeof(*conn), GFP_KERNEL);
    if (!conn) return -ENOMEM;
    conn->wdev = wdev;
    INIT_DELAYED_WORK(&conn->key_work, cfg80211_key_work);
    wdev->conn = conn;
    wdev->netdev = dev;
    wdev->identifier = ++rdev->wdev_id;
    INIT_LIST_HEAD(&wdev->event_list);
    spin_lock_init(&wdev->event_lock);
    list_add_tail(&wdev->list, &wiphy->wdev_list);
    wdev->registered = true;
    ++rdev->devlist_generation;
    return 0;
}

int cfg80211_register_netdevice(struct net_device *dev)
{
    if (!dev || !dev->ieee80211_ptr) return -EINVAL;
    return register_netdevice(dev);
}
EXPORT_SYMBOL(cfg80211_register_netdevice);

void cfg80211_unregister_wdev(struct wireless_dev *wdev)
{
    if (wdev && wdev->registered && wdev->netdev) unregister_netdevice(wdev->netdev);
}
EXPORT_SYMBOL(cfg80211_unregister_wdev);

void cfg80211_unregister_wdev_locked(struct wireless_dev *wdev)
{
    if (!wdev || !wdev->registered) return;
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
    wdev->registered = false;
    list_del_init(&wdev->list);
    ++rdev->devlist_generation;
    if (rdev->scan_req && rdev->scan_req->wdev == wdev) cfg80211_clear_scan(rdev);
    cfg80211_release_wdev(wdev);
    wdev->identifier = 0;
    wdev->netdev = NULL;
}

bool cfg80211_has_devices(void)
{
    return !list_empty(&cfg80211_rdev_list);
}

/* Serialize with network namespace publication and retain callback ownership
 * through event dispatch. A closed module may still have a visible interface. */
void cfg80211_process_rdev_events(void)
{
    struct cfg80211_registered_device *rdev;
    list_for_each_entry(rdev, &cfg80211_rdev_list, list) {
        struct wireless_dev *wdev;
        list_for_each_entry(wdev, &rdev->wiphy.wdev_list, list) {
            struct net_device *dev = dev_get_by_index(&init_net, wdev->netdev->ifindex);
            if (!dev) continue;
            if (mutex_trylock(&rdev->wiphy.mtx)) {
                if (rdev->scan_req && rdev->scan_req->wdev == wdev)
                    cfg80211_process_scan_done(rdev);
                cfg80211_process_wdev_events(wdev);
                wiphy_unlock(&rdev->wiphy);
            }
            dev_put(dev);
        }
    }
}

/* SPDX-License-Identifier: Apache-2.0 */
#include "usb.h"
#include <linux/errno.h>
#include <linux/string.h>

static void usb_release_interface_cache(struct kref *ref)
{
    struct usb_interface_cache *cache = container_of(ref, struct usb_interface_cache, ref);
    for (unsigned int i = 0; i < cache->num_altsetting; ++i)
        kfree(cache->altsetting[i].endpoint);
    kfree(cache);
}

static void usb_release_interface(struct device *dev)
{
    struct usb_interface *intf = to_usb_interface(dev);
    struct usb_interface_cache *cache = container_of(intf->altsetting, struct usb_interface_cache,
                                                      altsetting[0]);
    kref_put(&cache->ref, usb_release_interface_cache);
    usb_put_dev(interface_to_usbdev(intf));
    kfree(intf);
}

const struct device_type usb_if_device_type = {
    .name = "usb_interface", .release = usb_release_interface,
};

struct usb_interface *usb_get_intf(struct usb_interface *intf)
{
    return intf && get_device(&intf->dev) ? intf : NULL;
}
EXPORT_SYMBOL_GPL(usb_get_intf);
void usb_put_intf(struct usb_interface *intf)
{
    if (intf) put_device(&intf->dev);
}
EXPORT_SYMBOL_GPL(usb_put_intf);

struct usb_interface *usb_ifnum_to_if(const struct usb_device *dev, unsigned int ifnum)
{
    struct usb_host_config *config = dev->actconfig;
    if (!config) return NULL;
    for (unsigned int i = 0; i < config->desc.bNumInterfaces; ++i) {
        struct usb_interface *intf = config->interface[i];
        if (intf && intf->cur_altsetting->desc.bInterfaceNumber == ifnum) return intf;
    }
    return NULL;
}
EXPORT_SYMBOL_GPL(usb_ifnum_to_if);

struct usb_host_interface *usb_altnum_to_altsetting(const struct usb_interface *intf, unsigned int alt)
{
    for (unsigned int i = 0; i < intf->num_altsetting; ++i)
        if (intf->altsetting[i].desc.bAlternateSetting == alt) return &intf->altsetting[i];
    return NULL;
}
EXPORT_SYMBOL_GPL(usb_altnum_to_altsetting);

static int find_endpoints(struct usb_host_interface *alt, struct usb_endpoint_descriptor **bin,
                          struct usb_endpoint_descriptor **bout, struct usb_endpoint_descriptor **iin,
                          struct usb_endpoint_descriptor **iout, bool reverse)
{
    if (bin) *bin = NULL;
    if (bout) *bout = NULL;
    if (iin) *iin = NULL;
    if (iout) *iout = NULL;
    unsigned int n = alt->desc.bNumEndpoints;
    for (unsigned int i = 0; i < n; ++i) {
        struct usb_endpoint_descriptor *ep = &alt->endpoint[reverse ? n - i - 1 : i].desc;
        struct usb_endpoint_descriptor **dst = NULL;
        if (usb_endpoint_xfer_bulk(ep)) dst = usb_endpoint_dir_in(ep) ? bin : bout;
        if (usb_endpoint_xfer_int(ep)) dst = usb_endpoint_dir_in(ep) ? iin : iout;
        if (dst && !*dst) *dst = ep;
    }
    return (bin && !*bin) || (bout && !*bout) || (iin && !*iin) || (iout && !*iout) ? -ENXIO : 0;
}

int usb_find_common_endpoints(struct usb_host_interface *alt, struct usb_endpoint_descriptor **bin,
                              struct usb_endpoint_descriptor **bout, struct usb_endpoint_descriptor **iin,
                              struct usb_endpoint_descriptor **iout)
{
    return find_endpoints(alt, bin, bout, iin, iout, false);
}
EXPORT_SYMBOL_GPL(usb_find_common_endpoints);

int usb_find_common_endpoints_reverse(struct usb_host_interface *alt, struct usb_endpoint_descriptor **bin,
                                      struct usb_endpoint_descriptor **bout, struct usb_endpoint_descriptor **iin,
                                      struct usb_endpoint_descriptor **iout)
{
    return find_endpoints(alt, bin, bout, iin, iout, true);
}
EXPORT_SYMBOL_GPL(usb_find_common_endpoints_reverse);

/** @brief Validate supported USB endpoint geometry without masking invalid bits. */
static bool endpoint_valid(uint8_t speed, uint8_t type, uint16_t packet, uint8_t interval)
{
    if (!packet || (packet & 0xf800u)) return false;
    if (speed >= USB_SPEED_SUPER) {
        if (type == 2) return packet == 1024;
        if (type == 3) return interval && interval <= 16 && packet <= 1024;
        return false;
    }
    if (type == 2) {
        if (speed == USB_SPEED_HIGH) return packet == 512;
        return speed == USB_SPEED_FULL && (packet == 8 || packet == 16 || packet == 32 || packet == 64);
    }
    if (type == 3) {
        if (!interval) return false;
        if (speed == USB_SPEED_HIGH) return interval <= 16 && packet <= 1024;
        return packet <= (speed == USB_SPEED_LOW ? 8 : 64);
    }
    return true;
}

/** @brief Look up a descriptor without requiring an active configuration. */
struct usb_host_interface *usb_find_alt_setting(struct usb_host_config *config,
                                                 unsigned int number, unsigned int alt)
{
    for (unsigned int i = 0; i < config->desc.bNumInterfaces; ++i) {
        struct usb_interface_cache *cache = config->intf_cache[i];
        if (!cache || !cache->num_altsetting ||
            cache->altsetting[0].desc.bInterfaceNumber != number) continue;
        for (unsigned int j = 0; j < cache->num_altsetting; ++j)
            if (cache->altsetting[j].desc.bAlternateSetting == alt) return &cache->altsetting[j];
    }
    return NULL;
}
EXPORT_SYMBOL_GPL(usb_find_alt_setting);

struct usb_interface *usb_alloc_interface(struct usb_device *dev, struct usb_host_config *config,
                                          unsigned int index)
{
    struct usb_interface_cache *cache = config->intf_cache[index];
    struct usb_interface *intf = kzalloc(sizeof(*intf), GFP_KERNEL);
    if (!intf) return NULL;
    kref_get(&cache->ref);
    intf->altsetting = cache->altsetting;
    intf->num_altsetting = cache->num_altsetting;
    intf->cur_altsetting = usb_altnum_to_altsetting(intf, 0);
    if (!intf->cur_altsetting) intf->cur_altsetting = intf->altsetting;
    unsigned int number = intf->cur_altsetting->desc.bInterfaceNumber;
    for (unsigned int i = 0; i < USB_MAXIADS && config->intf_assoc[i]; ++i) {
        struct usb_interface_assoc_descriptor *iad = config->intf_assoc[i];
        if (number - iad->bFirstInterface < iad->bInterfaceCount) {
            intf->intf_assoc = iad;
            break;
        }
    }
    usb_get_dev(dev);
    intf->minor = -1;
    intf->authorized = 1;
    intf->dev.type = &usb_if_device_type;
    intf->dev.bus = &usb_bus_type;
    intf->dev.parent = &dev->dev;
    device_initialize(&intf->dev);
    if (dev_set_name(&intf->dev, "%s:%u.%u", dev_name(&dev->dev),
                     config->desc.bConfigurationValue, number)) {
        put_device(&intf->dev);
        return NULL;
    }
    return intf;
}

/* Count alternates before allocating them. Descriptor order is preserved,
 * including for devices whose interface numbers are not consecutive. */
static int parse_config(struct usb_device *dev, struct usb_host_config *config,
                        u8 *bytes, unsigned int length)
{
    if (length < USB_DT_CONFIG_SIZE || bytes[0] != USB_DT_CONFIG_SIZE || bytes[1] != USB_DT_CONFIG ||
        !bytes[4] || bytes[4] > USB_MAXINTERFACES || !bytes[5]) return -EINVAL;
    memcpy(&config->desc, bytes, USB_DT_CONFIG_SIZE);
    unsigned int total = le16_to_cpu(config->desc.wTotalLength);
    if (total != length) return -EINVAL;
    u8 indices[256] = {0};
    u16 counts[USB_MAXINTERFACES] = {0};
    unsigned int n = 0;
    for (unsigned int off = bytes[0]; off < total; off += bytes[off]) {
        u8 *d = bytes + off;
        if (total - off < 2 || d[0] < 2 || d[0] > total - off) return -EINVAL;
        if (d[1] != USB_DT_INTERFACE) continue;
        if (d[0] < USB_DT_INTERFACE_SIZE || d[4] > 30) return -EINVAL;
        if (!indices[d[2]]) {
            if (n >= config->desc.bNumInterfaces) return -EINVAL;
            indices[d[2]] = ++n;
        }
        if (++counts[indices[d[2]] - 1] > 256) return -EINVAL;
    }
    if (n != config->desc.bNumInterfaces) return -EINVAL;
    struct usb_host_interface *alt = NULL;
    struct usb_host_endpoint *ep = NULL;
    unsigned int seen = 0;
    bool need_ss = false;
    unsigned int associations = 0;
    for (unsigned int off = bytes[0]; off < total; off += bytes[off]) {
        u8 *d = bytes + off;
        if (need_ss) {
            if (d[1] != USB_DT_SS_ENDPOINT_COMP || d[0] != USB_DT_SS_EP_COMP_SIZE) return -EINVAL;
            memcpy(&ep->ss_ep_comp, d, sizeof(ep->ss_ep_comp));
            u16 bytes_per_interval = le16_to_cpu(ep->ss_ep_comp.wBytesPerInterval);
            if (d[2] > 15 || d[3] ||
                (usb_endpoint_xfer_bulk(&ep->desc) && bytes_per_interval) ||
                (usb_endpoint_xfer_int(&ep->desc) && (!bytes_per_interval ||
                 bytes_per_interval > usb_endpoint_maxp(&ep->desc) * (d[2] + 1)))) return -EINVAL;
            need_ss = false;
            continue;
        }
        if (d[1] == USB_DT_INTERFACE_ASSOCIATION) {
            if (d[0] < USB_DT_INTERFACE_ASSOCIATION_SIZE || !d[3]) return -EINVAL;
            if (associations < USB_MAXIADS)
                config->intf_assoc[associations++] = (struct usb_interface_assoc_descriptor *)d;
        } else if (d[1] == USB_DT_INTERFACE) {
            if (alt && seen != alt->desc.bNumEndpoints) return -EINVAL;
            unsigned int i = indices[d[2]] - 1;
            struct usb_interface_cache *cache = config->intf_cache[i];
            if (!cache) {
                cache = kzalloc(sizeof(*cache) + counts[i] * sizeof(*alt), GFP_KERNEL);
                if (!cache) return -ENOMEM;
                kref_init(&cache->ref);
                config->intf_cache[i] = cache;
            }
            if (usb_find_alt_setting(config, d[2], d[3])) return -EINVAL;
            alt = &cache->altsetting[cache->num_altsetting++];
            memcpy(&alt->desc, d, USB_DT_INTERFACE_SIZE);
            ep = NULL;
            seen = 0;
            if (d[4]) {
                alt->endpoint = kcalloc(d[4], sizeof(*alt->endpoint), GFP_KERNEL);
                if (!alt->endpoint) return -ENOMEM;
            }
        } else if (d[1] == USB_DT_ENDPOINT && alt) {
            if (d[0] < USB_DT_ENDPOINT_SIZE || !((d[2] & 15)) || (d[2] & 0x70) ||
                seen >= alt->desc.bNumEndpoints) return -EINVAL;
            for (unsigned int i = 0; i < seen; ++i)
                if (d[2] == alt->endpoint[i].desc.bEndpointAddress) return -EINVAL;
            ep = &alt->endpoint[seen++];
            memcpy(&ep->desc, d, d[0] < sizeof(ep->desc) ? d[0] : sizeof(ep->desc));
            INIT_LIST_HEAD(&ep->urb_list);
            if (!endpoint_valid(dev->speed, usb_endpoint_type(&ep->desc),
                                le16_to_cpu(ep->desc.wMaxPacketSize), d[6])) return -EINVAL;
            need_ss = dev->speed >= USB_SPEED_SUPER;
        } else if (alt) {
            if (d[1] == USB_DT_SS_ENDPOINT_COMP) return -EINVAL;
            if (ep) {
                if (!ep->extra) ep->extra = d;
                ep->extralen += d[0];
            } else {
                if (!alt->extra) alt->extra = d;
                alt->extralen += d[0];
            }
        } else {
            if (!config->extra) config->extra = d;
            config->extralen += d[0];
        }
    }
    if (!alt || seen != alt->desc.bNumEndpoints || need_ss) return -EINVAL;
    return 0;
}

/** @brief Release all configuration descriptor bytes and interface references. */
void usb_destroy_configuration(struct usb_device *dev)
{
    for (unsigned int i = 0; i < dev->descriptor.bNumConfigurations; ++i) {
        if (dev->config) {
            struct usb_host_config *config = &dev->config[i];
            for (unsigned int j = 0; j < USB_MAXINTERFACES; ++j)
                if (config->intf_cache[j])
                    kref_put(&config->intf_cache[j]->ref, usb_release_interface_cache);
        }
        if (dev->rawdescriptors) kfree(dev->rawdescriptors[i]);
    }
    kfree(dev->rawdescriptors);
    kfree(dev->config);
    dev->rawdescriptors = NULL;
    dev->actconfig = dev->config = NULL;
}

/** @brief Read the configuration headers and fetch each validated descriptor set.
 * @return Zero on success or negative errno, with no partial cache on failure.
 */
int usb_get_configuration(struct usb_device *dev)
{
    unsigned int n = dev->descriptor.bNumConfigurations;
    if (!n) return -EINVAL;
    if (dev->config) return 0;
    if (n > USB_MAXCONFIG) dev->descriptor.bNumConfigurations = n = USB_MAXCONFIG;
    int rc = -ENOMEM;
    dev->config = kcalloc(n, sizeof(*dev->config), GFP_KERNEL);
    dev->rawdescriptors = kcalloc(n, sizeof(*dev->rawdescriptors), GFP_KERNEL);
    if (!dev->config || !dev->rawdescriptors) goto fail;
    for (unsigned int i = 0; i < n; ++i) {
        struct usb_config_descriptor header;
        rc = usb_get_descriptor(dev, USB_DT_CONFIG, i, &header, USB_DT_CONFIG_SIZE);
        if (rc != USB_DT_CONFIG_SIZE) { if (rc >= 0) rc = -EPROTO; goto fail; }
        unsigned int size = le16_to_cpu(header.wTotalLength);
        if (size < USB_DT_CONFIG_SIZE) { rc = -EPROTO; goto fail; }
        u8 *bytes = kmalloc(size, GFP_KERNEL);
        if (!bytes) { rc = -ENOMEM; goto fail; }
        dev->rawdescriptors[i] = (char *)bytes;
        rc = usb_get_descriptor(dev, USB_DT_CONFIG, i, bytes, size);
        if (rc != (int)size) { if (rc >= 0) rc = -EPROTO; goto fail; }
        rc = parse_config(dev, &dev->config[i], bytes, size);
        if (rc) goto fail;
    }
    return 0;
fail:
    usb_destroy_configuration(dev);
    return rc;
}

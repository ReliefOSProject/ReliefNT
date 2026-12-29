/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <linux/err.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <reliefnt/netlink.h>
#include <reliefnt/text_stream.h>

/* The execution transaction serializes reservation, publication and removal.
 * The two Linux minor ranges are independent. Reserved numbers stay private
 * until both device_add operations and connector probing have succeeded. */
struct drm_node {
    struct drm_minor minor;
    struct device kdev;
    char name[16];
};
struct drm_card {
    struct drm_node primary, render;
    /* Separate devres list, never registered on the physical device bus. */
    struct device resources;
    bool published, parent_managed;
    unsigned char storage[] __attribute__((aligned(16)));
};
static struct drm_minor *minors[192];

/** @brief Borrow the cleanup list for the lifetime of a retained DRM reference. */
struct device *drm_resource_owner(struct drm_device *dev)
{
    return dev && dev->core ? &dev->core->resources : NULL;
}

struct drm_minor *drm_minor_lookup(unsigned int index)
{
    if (index >= 192) return NULL;
    struct drm_minor *minor = minors[index];
    return minor && minor->dev->registered ? minor : NULL;
}

struct drm_device *drm_next_device(unsigned int first)
{
    for (unsigned i = first; i < 64; ++i) {
        struct drm_minor *minor = drm_minor_lookup(i);
        if (minor) return minor->dev;
    }
    return NULL;
}

/** @brief Borrow the first published display for the legacy console and panic path. */
struct drm_device *drm_device_get(void)
{
    return drm_next_device(0);
}

static int reserve_minor(struct drm_device *dev, struct drm_node *node, int type)
{
    unsigned start = type == DRM_MINOR_RENDER ? 128 : 0;
    unsigned index = start;
    while (index < start + 64 && minors[index]) ++index;
    if (index == start + 64) return -ENOSPC;
    node->minor = (struct drm_minor){.index = (int)index, .type = type,
                                    .dev = dev, .kdev = &node->kdev};
    struct text_stream name = {.buffer = node->name, .capacity = sizeof(node->name) - 1};
    text_string(&name, start ? "renderD" : "card");
    text_unsigned(&name, index);
    node->name[name.written] = 0;
    minors[index] = &node->minor;
    return 0;
}

void drm_dev_get(struct drm_device *dev)
{
    if (dev) kref_get(&dev->ref);
}
EXPORT_SYMBOL(drm_dev_get);

/** @brief Free mode objects and minor reservations after the final open and owner. */
static void drm_dev_release(struct kref *ref)
{
    struct drm_device *dev = container_of(ref, struct drm_device, ref);
    if (dev->render) minors[dev->render->index] = NULL;
    if (dev->primary) minors[dev->primary->index] = NULL;
    if (dev->driver->release) dev->driver->release(dev);
    devres_release_all(drm_resource_owner(dev));
    if (dev->mode_config.next_id) drm_mode_config_cleanup(dev);
    put_device(dev->dev);
    kfree(dev->core);
}

void drm_dev_put(struct drm_device *dev)
{
    if (dev) kref_put(&dev->ref, drm_dev_release);
}
EXPORT_SYMBOL(drm_dev_put);

/** @brief Reserve minors and initialize the embedded device in one allocation. */
static struct drm_device *drm_alloc_embedded(const struct drm_driver *driver, struct device *parent,
                                             size_t size, size_t offset)
{
    if (!driver || !parent || offset % _Alignof(struct drm_device) ||
        offset > size || size - offset < sizeof(struct drm_device)) return ERR_PTR(-EINVAL);
    if (size > SIZE_MAX - sizeof(struct drm_card)) return ERR_PTR(-ENOMEM);
    if (!device_is_registered(parent)) return ERR_PTR(-ENODEV);
    struct drm_card *card = kzalloc(sizeof(*card) + size, GFP_KERNEL);
    if (!card) return ERR_PTR(-ENOMEM);
    struct drm_device *dev = (void *)(card->storage + offset);
    dev->core = card;
    spin_lock_init(&card->resources.devres_lock);
    kref_init(&dev->ref);
    dev->driver = driver;
    dev->driver_features = UINT32_MAX;
    dev->dev = get_device(parent);
    if (!dev->dev) { kfree(card); return ERR_PTR(-ENODEV); }
    if (parent->bus == &pci_bus_type) dev->pci = pci_native_identity(to_pci_dev(parent));
    int ret = reserve_minor(dev, &card->primary, DRM_MINOR_PRIMARY);
    if (ret) goto fail;
    dev->primary = &card->primary.minor;
    if (drm_core_check_feature(dev, DRIVER_RENDER)) {
        ret = reserve_minor(dev, &card->render, DRM_MINOR_RENDER);
        if (ret) goto fail;
        dev->render = &card->render.minor;
    }
    return dev;
fail:
    drm_dev_put(dev);
    return ERR_PTR(ret);
}

/** @brief Allocate an unpublished device with one caller-owned reference. */
struct drm_device *drm_dev_alloc(const struct drm_driver *driver, struct device *parent)
{
    return drm_alloc_embedded(driver, parent, sizeof(struct drm_device), 0);
}
EXPORT_SYMBOL(drm_dev_alloc);

static void drm_parent_put(void *data)
{
    drm_dev_put(data);
}

/** @copydoc __devm_drm_dev_alloc */
void *__devm_drm_dev_alloc(struct device *parent, const struct drm_driver *driver,
                           size_t size, size_t offset)
{
    struct drm_device *dev = drm_alloc_embedded(driver, parent, size, offset);
    if (IS_ERR(dev)) return dev;
    dev->core->parent_managed = true;
    int rc = devm_add_action_or_reset(parent, drm_parent_put, dev);
    if (rc) return ERR_PTR(rc);
    return dev->core->storage;
}
EXPORT_SYMBOL(__devm_drm_dev_alloc);

static void release_minor(struct device *kdev)
{
    struct drm_minor *minor = dev_get_drvdata(kdev);
    drm_dev_put(minor->dev);
}

static int register_minor(struct drm_node *node)
{
    struct drm_minor *minor = &node->minor;
    drm_dev_get(minor->dev);
    *minor->kdev = (struct device){
        .parent = minor->dev->dev, .init_name = node->name,
        .driver_data = minor, .release = release_minor,
    };
    int ret = device_register(minor->kdev);
    if (ret) put_device(minor->kdev);
    return ret;
}

int drm_dev_register(struct drm_device *dev, unsigned long flags)
{
    (void)flags;
    if (!dev || !dev->primary) return -EINVAL;
    struct drm_card *card = dev->core;
    if (card->published) return -EBUSY;
    /* Probe negotiates rendering features before either minor is published. */
    if (dev->render && (!drm_core_check_feature(dev, DRIVER_RENDER) ||
                        (dev->driver->render_ready && !dev->driver->render_ready(dev)))) {
        minors[dev->render->index] = NULL;
        dev->render = NULL;
    }
    int ret = register_minor(&card->primary);
    if (ret) return ret;
    if (dev->render) {
        ret = register_minor(&card->render);
        if (ret) {
            device_unregister(dev->primary->kdev);
            return ret;
        }
    }
    card->published = true;
    dev->registered = true;
    return 0;
}
EXPORT_SYMBOL(drm_dev_register);

/** @brief Close admission immediately. Existing OFDs retain their original minor. */
void drm_dev_unregister(struct drm_device *dev)
{
    if (!dev || !dev->registered) return;
    dev->registered = false;
    if (dev->render) device_unregister(dev->render->kdev);
    device_unregister(dev->primary->kdev);
}
EXPORT_SYMBOL(drm_dev_unregister);

/** @brief Publish a prepared controller after completing all modeset setup.
 * The caller retains ownership on error and must stop hardware before put.
 */
int drm_device_publish(struct pci_dev *pdev, struct drm_device *dev)
{
    if (!pdev || !dev || dev->dev != &pdev->dev) return -EINVAL;
    if (pci_get_drvdata(pdev)) return -EBUSY;
    int ret = 0;
    if (dev->driver->modeset_init) {
        ret = drmm_mode_config_init(dev);
        if (!ret) ret = dev->driver->modeset_init(dev);
        if (!ret && dev->mode_config.outputs) ret = drm_kms_probe_connectors(dev);
    }
    if (!ret) ret = drm_dev_register(dev, 0);
    if (!ret) pci_set_drvdata(pdev, dev);
    return ret;
}

/** @brief Attach a controller initialized separately from PCI driver binding. */
int drm_device_register(struct pci_dev *pdev, const struct drm_driver *driver)
{
    if (!pdev || !driver) return -EINVAL;
    struct drm_device *dev = pci_get_drvdata(pdev);
    if (dev) {
        for (struct drm_device *it = drm_next_device(0); it;
             it = drm_next_device(it->primary->index + 1))
            if (it == dev && it->dev == &pdev->dev && it->driver == driver) return 0;
        return -EBUSY;
    }
    dev = drm_dev_alloc(driver, &pdev->dev);
    if (IS_ERR(dev)) return PTR_ERR(dev);
    int ret = drm_device_publish(pdev, dev);
    if (ret) drm_dev_put(dev);
    return ret;
}

/** @brief Keep a single hardware instance for drivers with global controller state. */
int drm_pci_single_probe(struct pci_dev *pdev, const struct pci_device_id *id,
                         const struct drm_driver *driver,
                         int (*probe)(struct pci_dev *, const struct pci_device_id *))
{
    for (struct drm_device *it = drm_next_device(0); it;
         it = drm_next_device(it->primary->index + 1))
        if (it->driver == driver) return -ENODEV;
    if (pci_get_drvdata(pdev)) return -EBUSY;
    struct drm_device *dev = drm_dev_alloc(driver, &pdev->dev);
    if (IS_ERR(dev)) return PTR_ERR(dev);
    int ret = probe(pdev, id);
    if (!ret) {
        ret = drm_device_publish(pdev, dev);
        if (ret && driver->stop) driver->stop(dev);
    }
    if (ret) drm_dev_put(dev);
    return ret;
}

void drm_device_detach(struct drm_device *dev)
{
    if (!dev || dev_get_drvdata(dev->dev) != dev) return;
    dev_set_drvdata(dev->dev, NULL);
    drm_dev_unregister(dev);
    if (!dev->core->parent_managed) drm_dev_put(dev);
}

bool drm_device_is_registered(void)
{
    return drm_device_get() != NULL;
}

bool drm_device_render_node_ready(void)
{
    for (unsigned int i = 128; i < 192; ++i) {
        struct drm_minor *minor = drm_minor_lookup(i);
        if (minor && (!minor->dev->driver->render_ready || minor->dev->driver->render_ready(minor->dev)))
            return true;
    }
    return false;
}

int drm_device_pci_identity(struct pci_device *out)
{
    struct drm_device *dev = drm_device_get();
    if (!out || !dev) return -ENODEV;
    *out = dev->pci;
    return 0;
}

/** @brief Report hotplug on the actual PCI parent's primary node. */
void drm_device_hotplug(const struct drm_device *device)
{
    if (!device || !device->registered) return;
    if (device->mode_config.outputs) (void)drm_kms_probe_connectors(device);
    char path[64], properties[96];
    struct text_stream stream = {.buffer = path, .capacity = sizeof(path) - 1};
    text_string(&stream, "/devices/pci0000:00/0000:");
    text_hex(&stream, device->pci.bus, 2);
    text_string(&stream, ":");
    text_hex(&stream, device->pci.slot, 2);
    text_string(&stream, ".");
    text_hex(&stream, device->pci.function, 1);
    text_string(&stream, "/drm/");
    text_string(&stream, dev_name(device->primary->kdev));
    path[stream.written] = 0;
    stream = (struct text_stream){.buffer = properties, .capacity = sizeof(properties) - 1};
    static const char prefix[] = "HOTPLUG=1\0DEVNAME=dri/";
    static const char suffix[] = "\0DEVTYPE=drm_minor\0MAJOR=226\0MINOR=";
    text_bytes(&stream, prefix, sizeof(prefix) - 1);
    text_string(&stream, dev_name(device->primary->kdev));
    text_bytes(&stream, suffix, sizeof(suffix) - 1);
    text_unsigned(&stream, device->primary->index);
    properties[stream.written] = 0;
    netlink_uevent_change(path, "drm", properties, stream.written + 1);
}

struct drm_master *drm_master_create(void)
{
    struct drm_master *master = kzalloc(sizeof(*master), GFP_KERNEL);
    if (!master) return NULL;
    *master = (struct drm_master){.references = 1, .next_magic = 1};
    return master;
}

void drm_master_get(struct drm_master *master)
{
    if (master) ++master->references;
}

void drm_master_put(struct drm_master *master)
{
    if (!master || !master->references || --master->references) return;
    while (master->magics) {
        struct drm_magic_entry *entry = master->magics;
        master->magics = entry->next;
        kfree(entry);
    }
    kfree(master);
}

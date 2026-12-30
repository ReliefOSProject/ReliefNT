/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include "drm_sysfs.h"
#include <drm/drm_client.h>
#include <drm/drm_ioctl.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/srcu.h>
#include <linux/sprintf.h>
#include <linux/kobject.h>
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
    struct inode inode;
    struct address_space mapping;
    struct drm_vma_offset_manager offsets;
    /* Separate devres list, never registered on the physical device bus. */
    struct device resources;
    bool published;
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
    idr_destroy(&dev->object_name_idr);
    if (dev->mode_config.property_list.next) drm_mode_config_cleanup(dev);
    drm_vma_offset_manager_destroy(dev->vma_offset_manager);
    xa_destroy(&dev->anon_inode->i_mapping->i_pages);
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
    dev->anon_inode = &card->inode;
    dev->anon_inode->i_mapping = &card->mapping;
    card->mapping.host = dev->anon_inode;
    xa_init(&card->mapping.i_pages);
    dev->vma_offset_manager = &card->offsets;
    drm_vma_offset_manager_init(dev->vma_offset_manager, DRM_FILE_PAGE_OFFSET_START,
                                DRM_FILE_PAGE_OFFSET_SIZE);
    spin_lock_init(&dev->event_lock);
    INIT_LIST_HEAD(&dev->vblank_event_list);
    mutex_init(&dev->master_mutex);
    mutex_init(&dev->object_name_lock);
    idr_init(&dev->object_name_idr);
    mutex_init(&dev->clientlist_mutex);
    mutex_init(&dev->filelist_mutex);
    INIT_LIST_HEAD(&dev->clientlist);
    INIT_LIST_HEAD(&dev->filelist);
    INIT_LIST_HEAD(&dev->filelist_internal);
    spin_lock_init(&card->resources.devres_lock);
    kref_init(&dev->ref);
    dev->driver = driver;
    dev->driver_features = UINT32_MAX;
    dev->dev = get_device(parent);
    if (!dev->dev) { kfree(card); return ERR_PTR(-ENODEV); }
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

static const struct device_type drm_minor_type = { .name = "drm_minor" };
static const struct device_type drm_connector_type = { .name = "drm_connector" };

static void release_connector(struct device *dev)
{
    kfree(dev);
}

/** @brief Publish a connector under its owning primary minor. */
int drm_connector_register(struct drm_connector *connector)
{
    if (!connector || !connector->dev || !connector->name) return -EINVAL;
    if (connector->kdev) return 0;
    struct drm_minor *minor = connector->dev->primary;
    if (!minor || !device_is_registered(minor->kdev)) return -ENODEV;
    struct device *kdev = kzalloc(sizeof(*kdev), GFP_KERNEL);
    if (!kdev) return -ENOMEM;
    char *name = kasprintf(GFP_KERNEL, "card%d-%s", minor->index, connector->name);
    if (!name) {
        kfree(kdev);
        return -ENOMEM;
    }
    *kdev = (struct device) {
        .class = drm_class, .parent = minor->kdev, .type = &drm_connector_type,
        .init_name = name, .driver_data = connector, .release = release_connector,
    };
    int rc = device_register(kdev);
    kfree(name);
    if (rc) put_device(kdev);
    else connector->kdev = kdev;
    return rc;
}
EXPORT_SYMBOL(drm_connector_register);

void drm_connector_unregister(struct drm_connector *connector)
{
    if (!connector || !connector->kdev) return;
    struct device *kdev = connector->kdev;
    connector->kdev = NULL;
    device_unregister(kdev);
}
EXPORT_SYMBOL(drm_connector_unregister);

static void drm_connector_unregister_all(struct drm_device *dev)
{
    struct drm_connector *conn;
    list_for_each_entry(conn, &dev->mode_config.connector_list, head)
        drm_connector_unregister(conn);
}

static int register_minor(struct drm_node *node)
{
    struct drm_minor *minor = &node->minor;
    drm_dev_get(minor->dev);
    *minor->kdev = (struct device){
        .parent = minor->dev->dev, .init_name = node->name,
        .class = drm_class, .devt = MKDEV(DRM_MAJOR, minor->index), .type = &drm_minor_type,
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
    if (dev->render && !drm_core_check_feature(dev, DRIVER_RENDER)) {
        minors[dev->render->index] = NULL;
        dev->render = NULL;
    }
    if (dev->mode_config.num_connector) {
        int ret = drm_kms_probe_connectors(dev);
        if (ret) return ret;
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
    struct drm_connector *conn;
    list_for_each_entry(conn, &dev->mode_config.connector_list, head) {
        ret = drm_connector_register(conn);
        if (ret) {
            drm_connector_unregister_all(dev);
            if (dev->render) device_unregister(dev->render->kdev);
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
    drm_client_dev_unregister(dev);
    drm_atomic_wait_for_commits(dev);
    drm_connector_unregister_all(dev);
    if (dev->render) device_unregister(dev->render->kdev);
    device_unregister(dev->primary->kdev);
}
EXPORT_SYMBOL(drm_dev_unregister);

static DEFINE_SRCU(drm_unplug_srcu);

/** @brief Protect a hardware access against concurrent driver removal. */
bool drm_dev_enter(struct drm_device *dev, int *idx)
{
    *idx = srcu_read_lock(&drm_unplug_srcu);
    if (!drm_dev_is_unplugged(dev)) return true;
    srcu_read_unlock(&drm_unplug_srcu, *idx);
    return false;
}
EXPORT_SYMBOL(drm_dev_enter);

void drm_dev_exit(int idx)
{
    srcu_read_unlock(&drm_unplug_srcu, idx);
}
EXPORT_SYMBOL(drm_dev_exit);

/** @brief Reject new transactions and revoke mappings for a removed device. */
void drm_dev_unplug(struct drm_device *dev)
{
    __atomic_store_n(&dev->unplugged, true, __ATOMIC_RELEASE);
    synchronize_srcu(&drm_unplug_srcu);
    drm_dev_unregister(dev);
    if (dev->anon_inode)
        unmap_mapping_range(dev->anon_inode->i_mapping, 0, 0, 1);
}
EXPORT_SYMBOL(drm_dev_unplug);

/** @brief Report a hotplug on the primary DRM device. */
void drm_kms_helper_hotplug_event(struct drm_device *device)
{
    if (!device || !device->registered) return;
    if (device->mode_config.num_connector) (void)drm_kms_probe_connectors(device);
    char *envp[] = { "HOTPLUG=1", NULL };
    kobject_uevent_env(&device->primary->kdev->kobj, KOBJ_CHANGE, envp);
    drm_client_dev_hotplug(device);
}
EXPORT_SYMBOL(drm_kms_helper_hotplug_event);

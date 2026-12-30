/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dmaengine.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <asm/processor.h>
#include "dmaengine.h"

static LIST_HEAD(dma_device_list);
static DEFINE_MUTEX(dma_list_mutex);
static DEFINE_IDA(dma_ida);

static ssize_t dma_chan_show(struct device *dev, struct device_attribute *attr, char *buf);
static DEVICE_ATTR(memcpy_count, 0444, dma_chan_show, NULL);
static DEVICE_ATTR(bytes_transferred, 0444, dma_chan_show, NULL);
static DEVICE_ATTR(in_use, 0444, dma_chan_show, NULL);
static struct attribute *dma_dev_attrs[] = {
    &dev_attr_memcpy_count.attr, &dev_attr_bytes_transferred.attr, &dev_attr_in_use.attr, NULL,
};
ATTRIBUTE_GROUPS(dma_dev);

static ssize_t dma_chan_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct dma_chan_dev *class_dev = container_of(dev, struct dma_chan_dev, device);
    unsigned long value = 0;
    mutex_lock(&dma_list_mutex);
    struct dma_chan *chan = class_dev->chan;
    if (chan && attr == &dev_attr_in_use) value = chan->client_count;
    else if (chan) {
        unsigned int cpu;
        for_each_possible_cpu(cpu) {
            struct dma_chan_percpu *local = per_cpu_ptr(chan->local, cpu);
            value += attr == &dev_attr_memcpy_count ? local->memcpy_count : local->bytes_transferred;
        }
    }
    mutex_unlock(&dma_list_mutex);
    return chan ? sysfs_emit(buf, "%lu\n", value) : -ENODEV;
}

static void dma_chan_dev_release(struct device *dev)
{
    kfree(container_of(dev, struct dma_chan_dev, device));
}

static const struct class dma_devclass = {
    .name = "dma", .dev_release = dma_chan_dev_release, .dev_groups = dma_dev_groups,
};
static int __init dma_bus_init(void) { return class_register(&dma_devclass); }
arch_initcall(dma_bus_init);

int dma_async_device_channel_register(struct dma_device *device, struct dma_chan *chan,
                                       const char *name)
{
    int id = ida_alloc(&device->chan_ida, GFP_KERNEL);
    if (id < 0) return id;
    int ret = -ENOMEM;
    chan->local = alloc_percpu(struct dma_chan_percpu);
    if (!chan->local) goto release_id;
    struct dma_chan_dev *cd = kzalloc(sizeof(*cd), GFP_KERNEL);
    if (!cd) goto free_local;
    chan->device = device;
    chan->chan_id = id;
    chan->dev = cd;
    cd->dev_id = device->dev_id;
    cd->chan = chan;
    device_initialize(&cd->device);
    cd->device.class = &dma_devclass;
    cd->device.parent = device->dev;
    ret = name ? dev_set_name(&cd->device, "%s", name)
               : dev_set_name(&cd->device, "dma%dchan%d", device->dev_id, id);
    if (!ret) ret = device_add(&cd->device);
    if (!ret) {
        mutex_lock(&dma_list_mutex);
        device->chancnt++;
        mutex_unlock(&dma_list_mutex);
        return 0;
    }
    put_device(&cd->device);
    chan->dev = NULL;
free_local:
    free_percpu(chan->local);
    chan->local = NULL;
release_id:
    ida_free(&device->chan_ida, id);
    return ret;
}
EXPORT_SYMBOL_GPL(dma_async_device_channel_register);

void dma_async_device_channel_unregister(struct dma_device *device, struct dma_chan *chan)
{
    mutex_lock(&dma_list_mutex);
    struct dma_chan_dev *cd = chan->dev;
    if (!cd || !cd->chan) {
        mutex_unlock(&dma_list_mutex);
        return;
    }
    cd->chan = NULL;
    device->chancnt--;
    if (!chan->client_count) chan->dev = NULL;
    mutex_unlock(&dma_list_mutex);
    device_unregister(&cd->device);
    ida_free(&device->chan_ida, chan->chan_id);
    free_percpu(chan->local);
    chan->local = NULL;
}
EXPORT_SYMBOL_GPL(dma_async_device_channel_unregister);

static void dma_device_release(struct kref *ref)
{
    struct dma_device *device = container_of(ref, struct dma_device, ref);
    struct device *dev = device->dev;
    if (device->device_release) device->device_release(device);
    put_device(dev);
}

static bool dma_device_valid(struct dma_device *d)
{
    if (!d->dev || !d->device_issue_pending || !d->device_tx_status) return false;
#define REQUIRE_OP(cap, op) if (dma_has_cap(cap, d->cap_mask) && !d->device_prep_##op) return false
    REQUIRE_OP(DMA_MEMCPY, dma_memcpy);
    REQUIRE_OP(DMA_XOR, dma_xor);
    REQUIRE_OP(DMA_PQ, dma_pq);
    REQUIRE_OP(DMA_XOR_VAL, dma_xor_val);
    REQUIRE_OP(DMA_PQ_VAL, dma_pq_val);
    REQUIRE_OP(DMA_MEMSET, dma_memset);
    REQUIRE_OP(DMA_INTERRUPT, dma_interrupt);
    REQUIRE_OP(DMA_CYCLIC, dma_cyclic);
    REQUIRE_OP(DMA_INTERLEAVE, interleaved_dma);
#undef REQUIRE_OP
    return true;
}

/** @copydoc dma_async_device_register */
int dma_async_device_register(struct dma_device *device)
{
    if (!device) return -ENODEV;
    if (!dma_device_valid(device)) return -EIO;
    int ret = ida_alloc(&dma_ida, GFP_KERNEL);
    if (ret < 0) return ret;
    device->dev_id = ret;
    if (device->dev->driver) device->owner = device->dev->driver->owner;
    device->chancnt = 0;
    device->privatecnt = dma_has_cap(DMA_PRIVATE, device->cap_mask) ? 1 : 0;
    kref_init(&device->ref);
    ida_init(&device->chan_ida);
    struct dma_chan *chan;
    list_for_each_entry(chan, &device->channels, device_node) {
        ret = dma_async_device_channel_register(device, chan, NULL);
        if (ret) goto undo;
    }
    get_device(device->dev);
    mutex_lock(&dma_list_mutex);
    list_add_tail(&device->global_node, &dma_device_list);
    mutex_unlock(&dma_list_mutex);
    return 0;
undo:
    list_for_each_entry(chan, &device->channels, device_node) {
        if (!chan->dev) break;
        dma_async_device_channel_unregister(device, chan);
    }
    ida_destroy(&device->chan_ida);
    ida_free(&dma_ida, device->dev_id);
    return ret;
}
EXPORT_SYMBOL(dma_async_device_register);

void dma_async_device_unregister(struct dma_device *device)
{
    mutex_lock(&dma_list_mutex);
    list_del_init(&device->global_node);
    mutex_unlock(&dma_list_mutex);
    struct dma_chan *chan;
    list_for_each_entry(chan, &device->channels, device_node)
        dma_async_device_channel_unregister(device, chan);
    ida_destroy(&device->chan_ida);
    ida_free(&dma_ida, device->dev_id);
    kref_put(&device->ref, dma_device_release);
}
EXPORT_SYMBOL(dma_async_device_unregister);

static void dmaenginem_unregister(void *data) { dma_async_device_unregister(data); }

int dmaenginem_async_device_register(struct dma_device *device)
{
    int ret = dma_async_device_register(device);
    return ret ?: devm_add_action_or_reset(device->dev, dmaenginem_unregister, device);
}
EXPORT_SYMBOL(dmaenginem_async_device_register);

int dma_get_slave_caps(struct dma_chan *chan, struct dma_slave_caps *caps)
{
    if (!chan || !caps) return -EINVAL;
    struct dma_device *d = chan->device;
    if (!d->directions || (!dma_has_cap(DMA_SLAVE, d->cap_mask) &&
                           !dma_has_cap(DMA_CYCLIC, d->cap_mask))) return -ENXIO;
    *caps = (struct dma_slave_caps){
        .src_addr_widths = d->src_addr_widths, .dst_addr_widths = d->dst_addr_widths,
        .directions = d->directions, .min_burst = d->min_burst, .max_burst = d->max_burst,
        .max_sg_burst = d->max_sg_burst, .residue_granularity = d->residue_granularity,
        .cmd_pause = !!d->device_pause, .cmd_resume = !!d->device_resume,
        .cmd_terminate = !!d->device_terminate_all, .descriptor_reuse = d->descriptor_reuse,
    };
    if (d->device_caps) d->device_caps(chan, caps);
    return 0;
}
EXPORT_SYMBOL_GPL(dma_get_slave_caps);

/* Caller holds dma_list_mutex. The client pins both the provider and the
 * channel's class device until the last callback has been synchronized. */
static struct dma_chan *dma_claim_channel(struct dma_chan *chan)
{
    struct dma_device *d = chan->device;
    if (!chan->dev || !chan->dev->chan || chan->client_count || !try_module_get(d->owner))
        return NULL;
    if (d->device_alloc_chan_resources && d->device_alloc_chan_resources(chan) < 0) {
        module_put(d->owner);
        return NULL;
    }
    kref_get(&d->ref);
    get_device(&chan->dev->device);
    dma_cap_set(DMA_PRIVATE, d->cap_mask);
    d->privatecnt++;
    chan->client_count = 1;
    return chan;
}

static struct dma_chan *dma_match_channel(struct dma_device *d, dma_filter_fn fn, void *param)
{
    struct dma_chan *chan;
    list_for_each_entry(chan, &d->channels, device_node) {
        if (chan->client_count || !chan->dev || !chan->dev->chan) continue;
        if (fn && !fn(chan, param)) continue;
        return dma_claim_channel(chan);
    }
    return NULL;
}

struct dma_chan *dma_get_slave_channel(struct dma_chan *chan)
{
    mutex_lock(&dma_list_mutex);
    struct dma_chan *claimed = dma_claim_channel(chan);
    mutex_unlock(&dma_list_mutex);
    return claimed;
}
EXPORT_SYMBOL_GPL(dma_get_slave_channel);

struct dma_chan *dma_get_any_slave_channel(struct dma_device *device)
{
    mutex_lock(&dma_list_mutex);
    struct dma_chan *chan = dma_match_channel(device, NULL, NULL);
    mutex_unlock(&dma_list_mutex);
    return chan;
}
EXPORT_SYMBOL_GPL(dma_get_any_slave_channel);

struct dma_chan *__dma_request_channel(const dma_cap_mask_t *mask, dma_filter_fn fn,
                                        void *param, struct device_node *np)
{
    struct dma_device *d;
    struct dma_chan *chan = NULL;
    if (!mask || np) return NULL;
    mutex_lock(&dma_list_mutex);
    list_for_each_entry(d, &dma_device_list, global_node) {
        if (!bitmap_subset(mask->bits, d->cap_mask.bits, DMA_TX_TYPE_END)) continue;
        chan = dma_match_channel(d, fn, param);
        if (chan) break;
    }
    mutex_unlock(&dma_list_mutex);
    return chan;
}
EXPORT_SYMBOL_GPL(__dma_request_channel);

struct dma_chan *dma_request_chan_by_mask(const dma_cap_mask_t *mask)
{
    if (!mask) return ERR_PTR(-ENODEV);
    struct dma_chan *chan = __dma_request_channel(mask, NULL, NULL, NULL);
    if (chan) return chan;
    mutex_lock(&dma_list_mutex);
    int ret = list_empty(&dma_device_list) ? -EPROBE_DEFER : -ENODEV;
    mutex_unlock(&dma_list_mutex);
    return ERR_PTR(ret);
}
EXPORT_SYMBOL_GPL(dma_request_chan_by_mask);

/** @copydoc dma_request_chan */
struct dma_chan *dma_request_chan(struct device *dev, const char *name)
{
    if (!dev || !name) return ERR_PTR(-ENODEV);
    struct dma_chan *chan = NULL;
    struct dma_device *d;
    mutex_lock(&dma_list_mutex);
    list_for_each_entry(d, &dma_device_list, global_node) {
        if (!dma_has_cap(DMA_SLAVE, d->cap_mask)) continue;
        for (int i = 0; i < d->filter.mapcnt; i++) {
            const struct dma_slave_map *map = &d->filter.map[i];
            if (strcmp(name, map->slave) || strcmp(dev_name(dev), map->devname)) continue;
            chan = dma_match_channel(d, d->filter.fn, map->param);
            break;
        }
        if (chan) break;
    }
    mutex_unlock(&dma_list_mutex);
    if (!chan) return ERR_PTR(-EPROBE_DEFER);
    chan->name = kasprintf(GFP_KERNEL, "dma:%s", name);
    if (!chan->name) {
        dma_release_channel(chan);
        return ERR_PTR(-ENOMEM);
    }
    chan->slave = dev;
    if (sysfs_create_link(&dev->kobj, &chan->dev->device.kobj, chan->name))
        dev_warn(dev, "failed to link channel %s\n", name);
    return chan;
}
EXPORT_SYMBOL_GPL(dma_request_chan);

void dma_release_channel(struct dma_chan *chan)
{
    struct dma_device *d = chan->device;
    struct module *owner = d->owner;
    struct dma_chan_dev *cd = chan->dev;
    if (chan->slave) {
        sysfs_remove_link(&chan->slave->kobj, chan->name);
        kfree(chan->name);
        chan->slave = NULL;
        chan->name = NULL;
    }
    dmaengine_synchronize(chan);
    if (d->device_free_chan_resources) d->device_free_chan_resources(chan);
    mutex_lock(&dma_list_mutex);
    chan->client_count--;
    if (!cd->chan) chan->dev = NULL;
    if (!--d->privatecnt) dma_cap_clear(DMA_PRIVATE, d->cap_mask);
    mutex_unlock(&dma_list_mutex);
    put_device(&cd->device);
    kref_put(&d->ref, dma_device_release);
    module_put(owner);
}
EXPORT_SYMBOL_GPL(dma_release_channel);

void dma_async_tx_descriptor_init(struct dma_async_tx_descriptor *tx, struct dma_chan *chan)
{
    tx->chan = chan;
}
EXPORT_SYMBOL(dma_async_tx_descriptor_init);

enum dma_status dma_sync_wait(struct dma_chan *chan, dma_cookie_t cookie)
{
    unsigned long stop = jiffies + msecs_to_jiffies(5000);
    dma_async_issue_pending(chan);
    do {
        enum dma_status status = dma_async_is_tx_complete(chan, cookie, NULL, NULL);
        if (status != DMA_IN_PROGRESS) return status;
        cpu_relax();
    } while (time_before(jiffies, stop));
    return DMA_ERROR;
}
EXPORT_SYMBOL(dma_sync_wait);

enum dma_status dma_wait_for_async_tx(struct dma_async_tx_descriptor *tx)
{
    if (!tx) return DMA_COMPLETE;
    unsigned long stop = jiffies + msecs_to_jiffies(5000);
    dma_cookie_t cookie;
    while ((cookie = __atomic_load_n(&tx->cookie, __ATOMIC_ACQUIRE)) == -EBUSY) {
        if (time_after_eq(jiffies, stop)) return DMA_ERROR;
        cpu_relax();
    }
    return dma_sync_wait(tx->chan, cookie);
}
EXPORT_SYMBOL_GPL(dma_wait_for_async_tx);

void dma_issue_pending_all(void)
{
    struct dma_device *d;
    mutex_lock(&dma_list_mutex);
    list_for_each_entry(d, &dma_device_list, global_node) {
        if (dma_has_cap(DMA_PRIVATE, d->cap_mask)) continue;
        struct dma_chan *chan;
        list_for_each_entry(chan, &d->channels, device_node)
            if (chan->client_count) dma_async_issue_pending(chan);
    }
    mutex_unlock(&dma_list_mutex);
}
EXPORT_SYMBOL(dma_issue_pending_all);

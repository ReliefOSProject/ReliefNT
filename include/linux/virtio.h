/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_VIRTIO_H
#define _LINUX_VIRTIO_H
#include <linux/compiler.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/list.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/scatterlist.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_types.h>

struct virtio_device;
struct vring;

/** @brief A transport queue. The caller serializes submissions and completions. */
struct virtqueue {
    struct list_head list;
    void (*callback)(struct virtqueue *vq);
    const char *name;
    struct virtio_device *vdev;
    unsigned int index, num_free, num_max;
    bool reset;
    void *priv;
};

/** @brief Add outgoing chains followed by incoming ones. Buffers remain device
 * accessible until completion or reset. Returns zero or a negative errno.
 * Call virtqueue_kick after publishing the last chain in a batch. */
int virtqueue_add_sgs(struct virtqueue *vq, struct scatterlist *sgs[],
                      unsigned int out_sgs, unsigned int in_sgs, void *data, gfp_t gfp);
int virtqueue_add_outbuf(struct virtqueue *vq, struct scatterlist *sg, unsigned int num,
                         void *data, gfp_t gfp);
int virtqueue_add_inbuf(struct virtqueue *vq, struct scatterlist *sg, unsigned int num,
                        void *data, gfp_t gfp);
int virtqueue_add_inbuf_ctx(struct virtqueue *vq, struct scatterlist *sg, unsigned int num,
                            void *data, void *ctx, gfp_t gfp);
bool virtqueue_kick_prepare(struct virtqueue *vq);
bool virtqueue_notify(struct virtqueue *vq);
bool virtqueue_kick(struct virtqueue *vq);
/** @brief Return one completed token and its written length, or NULL if empty or broken. */
void *virtqueue_get_buf(struct virtqueue *vq, unsigned int *len);
void *virtqueue_get_buf_ctx(struct virtqueue *vq, unsigned int *len, void **ctx);
void virtqueue_disable_cb(struct virtqueue *vq);
unsigned int virtqueue_enable_cb_prepare(struct virtqueue *vq);
bool virtqueue_poll(struct virtqueue *vq, unsigned int last_used_idx);
bool virtqueue_enable_cb(struct virtqueue *vq);
bool virtqueue_enable_cb_delayed(struct virtqueue *vq);
/** @brief Reclaim one outstanding token after the device has stopped DMA. */
void *virtqueue_detach_unused_buf(struct virtqueue *vq);
unsigned int virtqueue_get_vring_size(const struct virtqueue *vq);
bool virtqueue_is_broken(const struct virtqueue *vq);
const struct vring *virtqueue_get_vring(const struct virtqueue *vq);
dma_addr_t virtqueue_get_desc_addr(const struct virtqueue *vq);
dma_addr_t virtqueue_get_avail_addr(const struct virtqueue *vq);
dma_addr_t virtqueue_get_used_addr(const struct virtqueue *vq);
int virtqueue_set_dma_premapped(struct virtqueue *vq);
int virtqueue_reset(struct virtqueue *vq, void (*recycle)(struct virtqueue *, void *));
int virtqueue_resize(struct virtqueue *vq, u32 num, void (*recycle)(struct virtqueue *, void *));
struct device *virtqueue_dma_dev(struct virtqueue *vq);
dma_addr_t virtqueue_dma_map_single_attrs(struct virtqueue *vq, void *ptr, size_t size,
                                          enum dma_data_direction dir, unsigned long attrs);
void virtqueue_dma_unmap_single_attrs(struct virtqueue *vq, dma_addr_t addr, size_t size,
                                      enum dma_data_direction dir, unsigned long attrs);
int virtqueue_dma_mapping_error(struct virtqueue *vq, dma_addr_t addr);
bool virtqueue_dma_need_sync(struct virtqueue *vq, dma_addr_t addr);
void virtqueue_dma_sync_single_range_for_cpu(struct virtqueue *vq, dma_addr_t addr,
                                             unsigned long offset, size_t size,
                                             enum dma_data_direction dir);
void virtqueue_dma_sync_single_range_for_device(struct virtqueue *vq, dma_addr_t addr,
                                                unsigned long offset, size_t size,
                                                enum dma_data_direction dir);

struct virtio_device {
    int index;
    bool failed, config_core_enabled, config_driver_disabled, config_change_pending;
    spinlock_t config_lock, vqs_list_lock;
    struct device dev;
    struct virtio_device_id id;
    const struct virtio_config_ops *config;
    const struct vringh_config_ops *vringh_config;
    struct list_head vqs;
    u64 features;
    void *priv;
};

struct virtio_driver {
    struct device_driver driver;
    const struct virtio_device_id *id_table;
    const unsigned int *feature_table;
    unsigned int feature_table_size;
    const unsigned int *feature_table_legacy;
    unsigned int feature_table_size_legacy;
    int (*validate)(struct virtio_device *);
    int (*probe)(struct virtio_device *);
    void (*scan)(struct virtio_device *);
    void (*remove)(struct virtio_device *);
    void (*config_changed)(struct virtio_device *);
    int (*freeze)(struct virtio_device *);
    int (*restore)(struct virtio_device *);
};

#define virtio_device_for_each_vq(vdev, vq) list_for_each_entry(vq, &(vdev)->vqs, list)
#define dev_to_virtio(d) container_of_const(d, struct virtio_device, dev)
#define drv_to_virtio(d) container_of_const(d, struct virtio_driver, driver)
/** @brief Initialize and publish a transport device. On failure call put_device. */
int register_virtio_device(struct virtio_device *dev);
void unregister_virtio_device(struct virtio_device *dev);
bool is_virtio_device(struct device *dev);
void virtio_add_status(struct virtio_device *dev, unsigned int status);
void virtio_reset_device(struct virtio_device *dev);
void virtio_break_device(struct virtio_device *dev);
void __virtio_unbreak_device(struct virtio_device *dev);
size_t virtio_max_dma_size(const struct virtio_device *dev);
void virtio_config_changed(struct virtio_device *dev);
void virtio_config_driver_disable(struct virtio_device *dev);
void virtio_config_driver_enable(struct virtio_device *dev);
int virtio_device_freeze(struct virtio_device *dev);
int virtio_device_restore(struct virtio_device *dev);
int __register_virtio_driver(struct virtio_driver *drv, struct module *owner);
void unregister_virtio_driver(struct virtio_driver *drv);
#define register_virtio_driver(drv) __register_virtio_driver(drv, THIS_MODULE)
#define module_virtio_driver(drv) module_driver(drv, register_virtio_driver, unregister_virtio_driver)
#endif

/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _KERNEL_VIRTIO_CONFIG_H
#define _KERNEL_VIRTIO_CONFIG_H
#include <linux/virtio.h>
#include <linux/bits.h>
#include <linux/byteorder/generic.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <uapi/linux/virtio_config.h>

struct irq_affinity;
struct cpumask;
struct virtio_shm_region { u64 addr, len; };
typedef void vq_callback_t(struct virtqueue *);
struct virtqueue_info {
    const char *name;
    vq_callback_t *callback;
    bool ctx;
};

struct virtio_config_ops {
    void (*get)(struct virtio_device *, unsigned int, void *, unsigned int);
    void (*set)(struct virtio_device *, unsigned int, const void *, unsigned int);
    u32 (*generation)(struct virtio_device *);
    u8 (*get_status)(struct virtio_device *);
    void (*set_status)(struct virtio_device *, u8);
    void (*reset)(struct virtio_device *);
    int (*find_vqs)(struct virtio_device *, unsigned int, struct virtqueue *[],
                    struct virtqueue_info [], struct irq_affinity *);
    void (*del_vqs)(struct virtio_device *);
    void (*synchronize_cbs)(struct virtio_device *);
    u64 (*get_features)(struct virtio_device *);
    int (*finalize_features)(struct virtio_device *);
    const char *(*bus_name)(struct virtio_device *);
    int (*set_vq_affinity)(struct virtqueue *, const struct cpumask *);
    const struct cpumask *(*get_vq_affinity)(struct virtio_device *, int);
    bool (*get_shm_region)(struct virtio_device *, struct virtio_shm_region *, u8);
    int (*disable_vq_and_reset)(struct virtqueue *);
    int (*enable_vq_after_reset)(struct virtqueue *);
};

void virtio_check_driver_offered_feature(const struct virtio_device *dev, unsigned int bit);
static inline bool __virtio_test_bit(const struct virtio_device *dev, unsigned int bit)
{
    return bit < 64 && (dev->features & BIT_ULL(bit));
}
static inline void __virtio_set_bit(struct virtio_device *dev, unsigned int bit)
{
    if (bit < 64)
        dev->features |= BIT_ULL(bit);
}
static inline void __virtio_clear_bit(struct virtio_device *dev, unsigned int bit)
{
    if (bit < 64)
        dev->features &= ~BIT_ULL(bit);
}
static inline bool virtio_has_feature(const struct virtio_device *dev, unsigned int bit)
{
    if (bit < VIRTIO_TRANSPORT_F_START)
        virtio_check_driver_offered_feature(dev, bit);
    return __virtio_test_bit(dev, bit);
}
static inline bool virtio_has_dma_quirk(const struct virtio_device *dev)
{
    return !virtio_has_feature(dev, VIRTIO_F_ACCESS_PLATFORM);
}
static inline int virtio_find_vqs(struct virtio_device *dev, unsigned int count,
                                  struct virtqueue *vqs[], struct virtqueue_info info[],
                                  struct irq_affinity *affinity)
{
    return dev->config->find_vqs(dev, count, vqs, info, affinity);
}
static inline struct virtqueue *virtio_find_single_vq(struct virtio_device *dev,
                                                       vq_callback_t *cb, const char *name)
{
    struct virtqueue_info info = { .name = name, .callback = cb };
    struct virtqueue *vq;
    int ret = virtio_find_vqs(dev, 1, &vq, &info, NULL);
    return ret ? ERR_PTR(ret) : vq;
}
static inline void virtio_synchronize_cbs(struct virtio_device *dev)
{
    if (dev->config->synchronize_cbs)
        dev->config->synchronize_cbs(dev);
}
/** @brief Make initialized buffers and callbacks visible before starting DMA. */
static inline void virtio_device_ready(struct virtio_device *dev)
{
    virtio_add_status(dev, VIRTIO_CONFIG_S_DRIVER_OK);
}
static inline const char *virtio_bus_name(struct virtio_device *dev)
{
    return dev->config->bus_name ? dev->config->bus_name(dev) : "virtio";
}
static inline int virtqueue_set_affinity(struct virtqueue *vq, const struct cpumask *mask)
{
    const struct virtio_config_ops *ops = vq->vdev->config;
    return ops->set_vq_affinity ? ops->set_vq_affinity(vq, mask) : 0;
}
static inline bool virtio_get_shm_region(struct virtio_device *dev,
                                         struct virtio_shm_region *region, u8 id)
{
    return dev->config->get_shm_region && dev->config->get_shm_region(dev, region, id);
}

/* Modern devices and the x86 legacy transport both use little endian fields. */
static inline bool virtio_is_little_endian(struct virtio_device *dev)
{
    (void)dev;
    return true;
}
#define DEFINE_VIRTIO_CONVERSION(bits) \
    static inline u##bits virtio##bits##_to_cpu(struct virtio_device *dev, __virtio##bits value) \
    { (void)dev; return le##bits##_to_cpu(value); } \
    static inline __virtio##bits cpu_to_virtio##bits(struct virtio_device *dev, u##bits value) \
    { (void)dev; return cpu_to_le##bits(value); }
DEFINE_VIRTIO_CONVERSION(16)
DEFINE_VIRTIO_CONVERSION(32)
DEFINE_VIRTIO_CONVERSION(64)
#undef DEFINE_VIRTIO_CONVERSION

/** @brief Retry multiword reads if the configuration generation changed. */
static inline void __virtio_cread_many(struct virtio_device *dev, unsigned int offset,
                                       void *buf, size_t count, size_t bytes)
{
    const struct virtio_config_ops *ops = dev->config;
    u32 gen;
    do {
        gen = ops->generation ? ops->generation(dev) : 0;
        for (size_t i = 0; i < count; ++i)
            ops->get(dev, offset + i * bytes, (u8 *)buf + i * bytes, bytes);
    } while (ops->generation && gen != ops->generation(dev));
}
#define DEFINE_VIRTIO_CONFIG_ACCESS(bits) \
    static inline u##bits virtio_cread##bits(struct virtio_device *dev, unsigned int offset) \
    { \
        u##bits value; \
        if (sizeof(value) > 4) \
            __virtio_cread_many(dev, offset, &value, 1, sizeof(value)); \
        else \
            dev->config->get(dev, offset, &value, sizeof(value)); \
        return value; \
    } \
    static inline void virtio_cwrite##bits(struct virtio_device *dev, unsigned int offset, u##bits value) \
    { dev->config->set(dev, offset, &value, sizeof(value)); }
DEFINE_VIRTIO_CONFIG_ACCESS(8)
DEFINE_VIRTIO_CONFIG_ACCESS(16)
DEFINE_VIRTIO_CONFIG_ACCESS(32)
DEFINE_VIRTIO_CONFIG_ACCESS(64)
#undef DEFINE_VIRTIO_CONFIG_ACCESS

#define virtio_cread(dev, type, field, ptr) do { \
    __typeof__(((type *)0)->field) __value; \
    _Static_assert(sizeof(__value) == sizeof(*(ptr)), "incorrect virtio config type"); \
    __virtio_cread_many((dev), offsetof(type, field), &__value, 1, sizeof(__value)); \
    *(ptr) = __value; \
} while (0)
#define virtio_cwrite(dev, type, field, ptr) do { \
    __typeof__(((type *)0)->field) __value = *(ptr); \
    _Static_assert(sizeof(__value) == sizeof(*(ptr)), "incorrect virtio config type"); \
    (dev)->config->set((dev), offsetof(type, field), &__value, sizeof(__value)); \
} while (0)
#define virtio_cread_le virtio_cread
#define virtio_cwrite_le virtio_cwrite
#define virtio_cread_bytes(dev, offset, buf, n) __virtio_cread_many(dev, offset, buf, n, 1)
#define virtio_cread_feature(dev, bit, type, field, ptr) ({ \
    int __ret = -ENOENT; \
    if (virtio_has_feature(dev, bit)) { \
        virtio_cread(dev, type, field, ptr); \
        __ret = 0; \
    } \
    __ret; \
})
#define virtio_cread_le_feature virtio_cread_feature
#endif

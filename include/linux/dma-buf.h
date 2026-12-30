/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_DMA_BUF_H
#define RELIEFNT_LINUX_DMA_BUF_H
#include <linux/ioctl.h>
#include <uapi/linux/dma-buf.h>
#include <linux/dma-direction.h>
#include <linux/dma-resv.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/scatterlist.h>
#include <linux/iosys-map.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/wait.h>

struct device;
struct dma_buf;
struct dma_buf_attachment {
    struct dma_buf *dmabuf;
    struct device *dev;
    struct list_head node;
    struct sg_table *sgt;
    enum dma_data_direction dir;
    bool peer2peer;
    void *importer_priv, *priv;
};
struct dma_buf_ops {
    bool cache_sgt_mapping;
    int (*attach)(struct dma_buf *dmabuf, struct dma_buf_attachment *attach);
    void (*detach)(struct dma_buf *dmabuf, struct dma_buf_attachment *attach);
    struct sg_table *(*map_dma_buf)(struct dma_buf_attachment *attach, enum dma_data_direction dir);
    void (*unmap_dma_buf)(struct dma_buf_attachment *attach, struct sg_table *sgt,
                          enum dma_data_direction dir);
    int (*begin_cpu_access)(struct dma_buf *dmabuf, enum dma_data_direction dir);
    int (*end_cpu_access)(struct dma_buf *dmabuf, enum dma_data_direction dir);
    int (*mmap)(struct dma_buf *dmabuf, struct vm_area_struct *vma);
    int (*vmap)(struct dma_buf *dmabuf, struct iosys_map *map);
    void (*vunmap)(struct dma_buf *dmabuf, struct iosys_map *map);
    void (*release)(struct dma_buf *dmabuf);
};

struct dma_buf_export_info {
    const char *exp_name;
    struct module *owner;
    const struct dma_buf_ops *ops;
    size_t size;
    int flags;
    struct dma_resv *resv;
    void *priv;
};
#define DEFINE_DMA_BUF_EXPORT_INFO(name) \
    struct dma_buf_export_info name = { .exp_name = KBUILD_MODNAME, .owner = THIS_MODULE }

struct dma_buf_poll_cb_t {
    struct dma_fence_cb cb;
    wait_queue_head_t *poll;
    __poll_t active;
    struct dma_fence *fence;
};

struct dma_buf {
    struct module *owner;
    size_t size;
    struct file *file;
    const struct dma_buf_ops *ops;
    const char *exp_name;
    void *priv;
    struct dma_resv *resv;
    struct list_head attachments;
    struct mutex lock;
    unsigned int vmapping_counter;
    struct iosys_map vmap_ptr;
    wait_queue_head_t poll;
    struct dma_buf_poll_cb_t cb_in, cb_out;
    const char *name;
};
static inline void get_dma_buf(struct dma_buf *dmabuf)
{
    get_file(dmabuf->file);
}
struct dma_buf *dma_buf_export(const struct dma_buf_export_info *exp_info);
int dma_buf_mmap(struct dma_buf *buf, struct vm_area_struct *vma, unsigned long pgoff);
int dma_buf_vmap(struct dma_buf *buf, struct iosys_map *map);
int dma_buf_vmap_unlocked(struct dma_buf *buf, struct iosys_map *map);
void dma_buf_vunmap(struct dma_buf *buf, struct iosys_map *map);
void dma_buf_vunmap_unlocked(struct dma_buf *buf, struct iosys_map *map);
struct dma_buf *dma_buf_get(int fd);
int dma_buf_fd(struct dma_buf *dmabuf, int flags);
void dma_buf_put(struct dma_buf *dmabuf);
struct dma_buf_attachment *dma_buf_attach(struct dma_buf *buf, struct device *dev);
void dma_buf_detach(struct dma_buf *buf, struct dma_buf_attachment *attach);
struct sg_table *dma_buf_map_attachment(struct dma_buf_attachment *attach,
                                         enum dma_data_direction dir);
void dma_buf_unmap_attachment(struct dma_buf_attachment *attach, struct sg_table *sgt,
                              enum dma_data_direction dir);
struct sg_table *dma_buf_map_attachment_unlocked(struct dma_buf_attachment *attach,
                                                  enum dma_data_direction dir);
void dma_buf_unmap_attachment_unlocked(struct dma_buf_attachment *attach, struct sg_table *sgt,
                                       enum dma_data_direction dir);
int dma_buf_begin_cpu_access(struct dma_buf *dmabuf, enum dma_data_direction dir);
int dma_buf_end_cpu_access(struct dma_buf *dmabuf, enum dma_data_direction dir);
#endif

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
    void (*release)(struct dma_buf *dmabuf);
};

struct dma_buf {
    size_t size;
    struct file *file;
    const struct dma_buf_ops *ops;
    const char *exp_name;
    void *priv;
    struct dma_resv *resv;
    struct list_head attachments;
};
static inline void get_dma_buf(struct dma_buf *dmabuf)
{
    get_file(dmabuf->file);
}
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

/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_PRIME_H
#define RELIEFNT_DRM_PRIME_H
#include <linux/dma-buf.h>
struct drm_device;
struct drm_gem_object;
struct drm_file;
struct dma_buf *drm_gem_dmabuf_export(struct drm_device *dev, struct dma_buf_export_info *info);
void drm_gem_dmabuf_release(struct dma_buf *buf);
int drm_gem_map_attach(struct dma_buf *buf, struct dma_buf_attachment *attach);
void drm_gem_map_detach(struct dma_buf *buf, struct dma_buf_attachment *attach);
struct sg_table *drm_gem_map_dma_buf(struct dma_buf_attachment *attach, enum dma_data_direction dir);
void drm_gem_unmap_dma_buf(struct dma_buf_attachment *attach, struct sg_table *sgt,
                           enum dma_data_direction dir);
int drm_gem_dmabuf_vmap(struct dma_buf *buf, struct iosys_map *map);
void drm_gem_dmabuf_vunmap(struct dma_buf *buf, struct iosys_map *map);
int drm_gem_dmabuf_mmap(struct dma_buf *buf, struct vm_area_struct *vma);
int drm_gem_prime_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma);
struct dma_buf *drm_gem_prime_export(struct drm_gem_object *obj, int flags);
struct dma_buf *drm_gem_prime_handle_to_dmabuf(struct drm_device *dev, struct drm_file *file,
                                               u32 handle, u32 flags);
int drm_gem_prime_handle_to_fd(struct drm_device *dev, struct drm_file *file,
                                u32 handle, u32 flags, int *prime_fd);
int drm_gem_prime_fd_to_handle(struct drm_device *dev, struct drm_file *file, int fd, u32 *handle);

unsigned long drm_prime_get_contiguous_size(struct sg_table *sgt);
struct sg_table *drm_prime_pages_to_sg(struct drm_device *dev, struct page **pages,
                                       unsigned int nr_pages);
int drm_prime_sg_to_page_array(struct sg_table *sgt, struct page **pages, int max_pages);
int drm_prime_sg_to_dma_addr_array(struct sg_table *sgt, dma_addr_t *addrs, int max_pages);

struct drm_gem_object *drm_gem_prime_import_dev(struct drm_device *dev,
                                                struct dma_buf *dma_buf,
                                                struct device *attach_dev);
struct drm_gem_object *drm_gem_prime_import(struct drm_device *dev, struct dma_buf *dma_buf);
void drm_prime_gem_destroy(struct drm_gem_object *obj, struct sg_table *sg);
#endif

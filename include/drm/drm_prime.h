/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_PRIME_H
#define RELIEFNT_DRM_PRIME_H
#include <linux/dma-buf.h>
struct drm_device;
struct drm_gem_object;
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

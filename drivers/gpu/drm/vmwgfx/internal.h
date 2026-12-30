/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SVGA_INTERNAL_H
#define RELIEFNT_SVGA_INTERNAL_H

#include <linux/workqueue.h>
#include <linux/dma-resv.h>
#include <drm/drm_client.h>
#include "../drm_internal.h"
#include "fifo.h"

#define SVGA_VRAM_MAPS 8

struct svga_vram_map {
    uint8_t *address;
    uint64_t start, end; /* byte offsets into BAR1, page-aligned */
};

/* Task callbacks run with DRM execution ownership. The ISR only acknowledges
 * the dedicated IRQ status port and schedules retirement work. */
#define SVGA_MAX_OUTPUTS 8u

struct vmw_display_unit {
    struct drm_crtc crtc;
    struct drm_encoder encoder;
    struct drm_connector connector;
    struct drm_plane primary, cursor;
};

struct svga_device {
    struct vmw_display_unit *units;
    struct drm_private_obj *topology;
    struct drm_client_dev client;
    struct drm_property *hotplug_mode_update_property;
    struct delayed_work retire_work;
    u64 fence_context, fence_seqno;
    struct pci_dev *pdev;
    struct svga_fifo fifo;
    volatile uint32_t *fifo_map;
    struct svga_vram_map vram[SVGA_VRAM_MAPS];
    unsigned vram_count;
    uint32_t vram_bytes, fifo_bytes;
    uint32_t caps, caps2, max_width, max_height;
    uint32_t boot_width, boot_height;
    uint32_t original_id, original_config;
    uint32_t irq, irq_mask, original_irq_mask;
    uint16_t port, original_command;
    bool claimed, ready, fifo_changed, dma_enabled, irq_capable, quiesced;
};

extern struct svga_device svga;

/* Only a command submitted on the same FIFO can rely on implicit ordering. */
static inline bool vmw_resv_busy(struct dma_resv *resv, enum dma_resv_usage usage, bool fifo)
{
    struct dma_resv_iter it;
    struct dma_fence *fence;
    dma_resv_iter_begin(&it, resv, usage);
    dma_resv_for_each_fence_unlocked(&it, fence) {
        if (!fifo || fence->context != svga.fence_context) break;
    }
    dma_resv_iter_end(&it);
    return fence != NULL;
}
extern const struct drm_driver svga_driver;
static inline struct drm_device *svga_drm_device(void)
{
    return svga.pdev ? pci_get_drvdata(svga.pdev) : NULL;
}

uint32_t svga_read(uint32_t reg);
void svga_write(uint32_t reg, uint32_t value);
void svga_enable_dma(void);
int svga_device_probe(struct pci_dev *pdev, const struct pci_device_id *id);
void svga_device_stop(void);

bool svga_kms_active(void);
void svga_kms_vt_release(void);

#endif

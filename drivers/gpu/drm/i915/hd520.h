/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_I915_H
#define RELIEFNT_DRM_I915_H

#include <linux/workqueue.h>
#include <drm/drm_client.h>
#include "../drm_internal.h"
#include <drm/drm_mode.h>
#include <linux/dma-mapping.h>
#include <reliefnt/framebuffer.h>

#define HD520_PAGE 4096u
#define HD520_MIB (1024u * 1024u)
#define HD520_MAX_FRAME (32u * HD520_MIB)
#define HD520_RING_BYTES (64u * 1024u)
#define HD520_PHY_LIMIT (1ULL << 39)
#define HD520_SURFACE_MASK 0xfffff000u
#define HD520_TIMEOUT_US 100000u

#define HD520_FORCEWAKE 0xa188u
#define HD520_FORCEWAKE_ACK 0x130044u
#define HD520_RENDER_WAKE 0xa278u
#define HD520_RENDER_ACK 0xd84u
#define HD520_GGTT_FLUSH 0x101008u

struct hd520_deadline {
    uint64_t expires;
    uint32_t polls;
};

/* The surface and engine are owned independently. A submitted flip can still
 * latch after a timeout, even when the blitter is completely idle. */
struct hd520_display {
    struct drm_display_mode mode;
    uint32_t pitch, bytes, firmware_address, latched_address;
    uint32_t target_address, previous_frame, latched_frame;
    uint32_t power, plane, ddi, timings[6];
    uint64_t *firmware_entries;
    uint32_t firmware_pages;
    struct hd520_deadline deadline;
    bool flip_pending;
};

struct hd520_mapping {
    uint32_t address, pages, mapped;
    uint64_t physical;
};

struct hd520_blitter {
    uint32_t tail, saved_start, saved_head, saved_tail, saved_control;
    uint32_t saved_mode, saved_status_mask, saved_irq_mask;
    uint64_t sequence;
    struct hd520_deadline deadline;
    bool claimed, pending;
};

struct hd520_buffer {
    void *cpu;
    dma_addr_t dma_addr;
    size_t size;
};

struct hd520_buffers {
    struct hd520_buffer ring, fence, scanout[2], probe;
    struct hd520_mapping ring_map, fence_map, scanout_map[2], source_map;
    uint64_t *original_entries;
    uint32_t arena_first;
    struct drm_gem_object *source_bo;
};

struct intel_crtc {
    struct drm_crtc base;
    struct drm_plane primary;
    struct drm_connector connector;
    struct drm_encoder encoder;
};

struct hd520_device {
    struct drm_client_dev client;
    struct delayed_work retire_work;
    struct pci_dev *pdev;
    volatile uint32_t *mmio;
    volatile uint64_t *ggtt;
    uint64_t gttmmadr, gmadr;
    uint32_t ggtt_bytes;
    uint16_t command;
    uint8_t pm_cap;
    bool awake, render_awake, mastering, ready, fault, flushopt;
    struct hd520_display display;
    struct hd520_buffers buffers;
    struct hd520_blitter blitter;
    int front, back;
};

struct hd520_surface {
    uint32_t address, width, height, pitch, bytes;
};

extern struct hd520_device hd520;

uint32_t hd520_read(const struct hd520_device *device, uint32_t reg);
void hd520_write(struct hd520_device *device, uint32_t reg, uint32_t value);
bool hd520_accessible(const struct hd520_device *device);
struct hd520_deadline hd520_deadline(uint32_t usec);
bool hd520_poll(struct hd520_deadline *deadline);
int hd520_wait(const struct hd520_device *device, uint32_t reg,
               uint32_t mask, uint32_t value);

int hd520_display_probe(struct hd520_device *device, const struct framebuffer *fb,
                         uint64_t physical);
int hd520_display_validate(const struct hd520_device *device);
int hd520_display_flip(struct hd520_device *device, uint32_t address);
int hd520_display_poll(struct hd520_device *device);
int hd520_display_restore(struct hd520_device *device);

int hd520_ggtt_prepare(struct hd520_device *device);
int hd520_ggtt_map(struct hd520_device *device, struct hd520_mapping *mapping,
                   uint64_t physical, uint32_t pages);
int hd520_ggtt_check(const struct hd520_device *device,
                     const struct hd520_mapping *mapping);
int hd520_ggtt_unmap(struct hd520_device *device, struct hd520_mapping *mapping);
int hd520_ggtt_clear(struct hd520_device *device);

void hd520_cache_flush(const struct hd520_device *device, const void *cpu, uint32_t bytes);
void hd520_cache_flush_rect(const struct hd520_device *device, const void *cpu, uint32_t pitch,
                            struct framebuffer_damage rect);
int hd520_blitter_start(struct hd520_device *device);
int hd520_blitter_submit(struct hd520_device *device, const struct hd520_surface *source,
                         const struct hd520_surface *target, struct framebuffer_damage rect);
int hd520_blitter_poll(struct hd520_device *device);
int hd520_blitter_drain(struct hd520_device *device);
int hd520_blitter_stop(struct hd520_device *device);

int intel_modeset_init(struct drm_device *dev);
int hd520_device_probe(struct pci_dev *pdev, const struct pci_device_id *id);
void hd520_device_stop(void);
int hd520_present(struct hd520_device *device, struct drm_gem_object *bo, uint32_t pitch,
                  uint32_t index, struct framebuffer_damage rect);
int hd520_present_poll(struct hd520_device *device);
int hd520_present_cancel(struct hd520_device *device);

#endif

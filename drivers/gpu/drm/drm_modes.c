/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include "drm_internal.h"
#include <limits.h>
#include <linux/slab.h>
#include <reliefnt/text_stream.h>

struct drm_display_mode *drm_mode_create(struct drm_device *dev)
{
    (void)dev;
    struct drm_display_mode *mode = kzalloc(sizeof(*mode), GFP_KERNEL);
    if (mode) INIT_LIST_HEAD(&mode->head);
    return mode;
}
EXPORT_SYMBOL(drm_mode_create);

void drm_mode_destroy(struct drm_device *dev, struct drm_display_mode *mode)
{
    (void)dev;
    kfree(mode);
}
EXPORT_SYMBOL(drm_mode_destroy);

void drm_mode_copy(struct drm_display_mode *dst, const struct drm_display_mode *src)
{
    struct list_head head = dst->head;
    *dst = *src;
    dst->head = head;
}
EXPORT_SYMBOL(drm_mode_copy);

struct drm_display_mode *drm_mode_duplicate(struct drm_device *dev,
                                            const struct drm_display_mode *src)
{
    struct drm_display_mode *mode = drm_mode_create(dev);
    if (mode) drm_mode_copy(mode, src);
    return mode;
}
EXPORT_SYMBOL(drm_mode_duplicate);

bool drm_mode_match(const struct drm_display_mode *a, const struct drm_display_mode *b,
                    unsigned int flags)
{
    if (a == b) return true;
    if (!a || !b) return false;
    if ((flags & DRM_MODE_MATCH_TIMINGS) &&
        (a->hdisplay != b->hdisplay || a->hsync_start != b->hsync_start ||
         a->hsync_end != b->hsync_end || a->htotal != b->htotal || a->hskew != b->hskew ||
         a->vdisplay != b->vdisplay || a->vsync_start != b->vsync_start ||
         a->vsync_end != b->vsync_end || a->vtotal != b->vtotal || a->vscan != b->vscan))
        return false;
    if ((flags & DRM_MODE_MATCH_CLOCK) && a->clock != b->clock &&
        (!a->clock || !b->clock || 1000000000 / a->clock != 1000000000 / b->clock))
        return false;
    uint32_t diff = a->flags ^ b->flags;
    if ((flags & DRM_MODE_MATCH_FLAGS) && (diff & ~DRM_MODE_FLAG_3D_MASK)) return false;
    if ((flags & DRM_MODE_MATCH_3D_FLAGS) && (diff & DRM_MODE_FLAG_3D_MASK)) return false;
    return !(flags & DRM_MODE_MATCH_ASPECT_RATIO) || a->picture_aspect_ratio == b->picture_aspect_ratio;
}
EXPORT_SYMBOL(drm_mode_match);

bool drm_mode_equal(const struct drm_display_mode *a, const struct drm_display_mode *b)
{
    return drm_mode_match(a, b, DRM_MODE_MATCH_TIMINGS | DRM_MODE_MATCH_CLOCK |
                           DRM_MODE_MATCH_FLAGS | DRM_MODE_MATCH_3D_FLAGS | DRM_MODE_MATCH_ASPECT_RATIO);
}
EXPORT_SYMBOL(drm_mode_equal);

void drm_mode_probed_add(struct drm_connector *connector, struct drm_display_mode *mode)
{
    list_add_tail(&mode->head, &connector->probed_modes);
}
EXPORT_SYMBOL(drm_mode_probed_add);

void drm_modes_destroy_list(struct drm_device *dev, struct list_head *head)
{
    while (!list_empty(head)) {
        struct drm_display_mode *mode = list_first_entry(head, struct drm_display_mode, head);
        list_del(&mode->head);
        drm_mode_destroy(dev, mode);
    }
}

/* Replacement is serialized by the DRM execution owner. Failed probes
 * discard only candidates, leaving the last published list intact. */
int drm_helper_probe_single_connector_modes(struct drm_connector *conn,
                                           unsigned int max_x, unsigned int max_y)
{
    const struct drm_connector_helper_funcs *helper = conn->helper_private;
    enum drm_connector_status old = conn->status;
    conn->status = conn->funcs->detect ? conn->funcs->detect(conn, true) :
                                         connector_status_connected;
    if (conn->status != connector_status_disconnected && helper && helper->get_modes) {
        int ret = helper->get_modes(conn);
        if (ret < 0) {
            drm_modes_destroy_list(conn->dev, &conn->probed_modes);
            conn->status = old;
            return ret;
        }
    }
    drm_modes_destroy_list(conn->dev, &conn->modes);
    int count = 0;
    while (!list_empty(&conn->probed_modes)) {
        struct drm_display_mode *m = list_first_entry(&conn->probed_modes, struct drm_display_mode, head);
        list_del(&m->head);
        m->status = drm_mode_validate_driver(conn->dev, m);
        if (m->status == MODE_OK && helper && helper->mode_valid)
            m->status = helper->mode_valid(conn, m);
        if (m->status != MODE_OK || conn->status == connector_status_disconnected ||
            (max_x && m->hdisplay > max_x) || (max_y && m->vdisplay > max_y)) {
            drm_mode_destroy(conn->dev, m);
            continue;
        }
        struct drm_display_mode *other;
        list_for_each_entry(other, &conn->modes, head) {
            if (drm_mode_equal(m, other)) {
                other->type |= m->type;
                drm_mode_destroy(conn->dev, m);
                m = NULL;
                break;
            }
        }
        if (!m) continue;
        list_add_tail(&m->head, &conn->modes);
        ++count;
    }
    drm_mode_sort(&conn->modes);
    return count;
}
EXPORT_SYMBOL(drm_helper_probe_single_connector_modes);

int drm_kms_probe_connectors(const struct drm_device *dev)
{
    const struct drm_mode_config *cfg = &dev->mode_config;
    struct drm_connector *c;
    list_for_each_entry(c, &cfg->connector_list, head) {
        int ret = c->funcs->fill_modes(c, cfg->max_width, cfg->max_height);
        if (ret < 0) return ret;
    }
    return 0;
}

int drm_mode_vrefresh(const struct drm_display_mode *mode)
{
    if (!mode->htotal || !mode->vtotal || mode->clock <= 0) return 0;
    uint64_t pixels = (uint64_t)mode->htotal * mode->vtotal;
    uint64_t hz = (uint64_t)mode->clock * 1000;
    if (mode->flags & DRM_MODE_FLAG_INTERLACE) hz *= 2;
    if (mode->flags & DRM_MODE_FLAG_DBLSCAN) pixels *= 2;
    if (mode->vscan > 1) pixels *= mode->vscan;
    return (int)((hz + pixels / 2) / pixels);
}
EXPORT_SYMBOL(drm_mode_vrefresh);

void drm_mode_set_name(struct drm_display_mode *mode)
{
    struct text_stream out = {.buffer = mode->name, .capacity = sizeof(mode->name) - 1};
    text_unsigned(&out, mode->hdisplay);
    text_string(&out, "x");
    text_unsigned(&out, mode->vdisplay);
    if (mode->flags & DRM_MODE_FLAG_INTERLACE) text_string(&out, "i");
    mode->name[out.written] = 0;
}
EXPORT_SYMBOL(drm_mode_set_name);

enum drm_mode_status drm_mode_validate_driver(struct drm_device *dev,
                                              const struct drm_display_mode *mode)
{
    if ((mode->type & ~DRM_MODE_TYPE_ALL) || (mode->flags & ~DRM_MODE_FLAG_ALL) ||
        (mode->flags & DRM_MODE_FLAG_3D_MASK) > DRM_MODE_FLAG_3D_MAX)
        return MODE_BAD;
    if (mode->clock <= 0) return MODE_CLOCK_LOW;
    if (!mode->hdisplay || mode->hdisplay > mode->hsync_start ||
        mode->hsync_start > mode->hsync_end || mode->hsync_end > mode->htotal)
        return MODE_H_ILLEGAL;
    if (!mode->vdisplay || mode->vdisplay > mode->vsync_start ||
        mode->vsync_start > mode->vsync_end || mode->vsync_end > mode->vtotal)
        return MODE_V_ILLEGAL;
    const struct drm_mode_config_funcs *funcs = dev->mode_config.funcs;
    return funcs && funcs->mode_valid ? funcs->mode_valid(dev, mode) : MODE_OK;
}
EXPORT_SYMBOL(drm_mode_validate_driver);

/* The wire type carries the aspect ratio inside flags and a cached refresh
 * rate. The kernel keeps the aspect ratio separate and derives the refresh
 * rate from the actual pixel clock and total blanking intervals. */
static void copy_name(char *out, const char *in)
{
    unsigned int i = 0;
    while (i + 1 < DRM_DISPLAY_MODE_LEN && in[i]) {
        out[i] = in[i];
        ++i;
    }
    __builtin_memset(out + i, 0, DRM_DISPLAY_MODE_LEN - i);
}

int drm_mode_convert_umode(struct drm_device *dev, struct drm_display_mode *out,
                           const struct drm_mode_modeinfo *in)
{
    if (in->clock > INT_MAX || in->vrefresh > INT_MAX) return -ERANGE;
    uint32_t aspect = (in->flags & DRM_MODE_FLAG_PIC_AR_MASK) / DRM_MODE_FLAG_PIC_AR_4_3;
    if (aspect >= HDMI_PICTURE_ASPECT_RESERVED) return -EINVAL;
    *out = (struct drm_display_mode){
        .clock = in->clock, .hdisplay = in->hdisplay, .hsync_start = in->hsync_start,
        .hsync_end = in->hsync_end, .htotal = in->htotal, .hskew = in->hskew,
        .vdisplay = in->vdisplay, .vsync_start = in->vsync_start, .vsync_end = in->vsync_end,
        .vtotal = in->vtotal, .vscan = in->vscan, .type = in->type & DRM_MODE_TYPE_ALL,
        .flags = in->flags & ~DRM_MODE_FLAG_PIC_AR_MASK, .picture_aspect_ratio = aspect,
    };
    copy_name(out->name, in->name);
    out->status = drm_mode_validate_driver(dev, out);
    return out->status == MODE_OK ? 0 : -EINVAL;
}

void drm_mode_convert_to_umode(struct drm_mode_modeinfo *out, const struct drm_display_mode *in)
{
    *out = (struct drm_mode_modeinfo){
        .clock = in->clock, .hdisplay = in->hdisplay, .hsync_start = in->hsync_start,
        .hsync_end = in->hsync_end, .htotal = in->htotal, .hskew = in->hskew,
        .vdisplay = in->vdisplay, .vsync_start = in->vsync_start, .vsync_end = in->vsync_end,
        .vtotal = in->vtotal, .vscan = in->vscan, .type = in->type,
        .flags = in->flags, .vrefresh = drm_mode_vrefresh(in),
    };
    if ((unsigned int)in->picture_aspect_ratio < HDMI_PICTURE_ASPECT_RESERVED)
        out->flags |= in->picture_aspect_ratio * DRM_MODE_FLAG_PIC_AR_4_3;
    copy_name(out->name, in->name);
}

void drm_set_preferred_mode(struct drm_connector *connector, int hpref, int vpref)
{
    struct drm_display_mode *m;
    list_for_each_entry(m, &connector->probed_modes, head)
        if (m->hdisplay == hpref && m->vdisplay == vpref)
            m->type |= DRM_MODE_TYPE_PREFERRED;
}
EXPORT_SYMBOL(drm_set_preferred_mode);

static bool mode_precedes(const struct drm_display_mode *a, const struct drm_display_mode *b)
{
    if ((a->type ^ b->type) & DRM_MODE_TYPE_PREFERRED)
        return a->type & DRM_MODE_TYPE_PREFERRED;
    unsigned int pixels_a = (unsigned int)a->hdisplay * a->vdisplay;
    unsigned int pixels_b = (unsigned int)b->hdisplay * b->vdisplay;
    if (pixels_a != pixels_b) return pixels_a > pixels_b;
    int hz_a = drm_mode_vrefresh(a), hz_b = drm_mode_vrefresh(b);
    if (hz_a != hz_b) return hz_a > hz_b;
    return a->clock > b->clock;
}

/** @brief Stable order by preference, area, refresh rate, then pixel clock. */
void drm_mode_sort(struct list_head *mode_list)
{
    struct drm_display_mode *mode, *next;
    list_for_each_entry_safe(mode, next, mode_list, head) {
        struct list_head *pos = mode->head.prev;
        while (pos != mode_list && mode_precedes(mode, list_entry(pos, struct drm_display_mode, head)))
            pos = pos->prev;
        if (pos != mode->head.prev) list_move(&mode->head, pos);
    }
}
EXPORT_SYMBOL(drm_mode_sort);

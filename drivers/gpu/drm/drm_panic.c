/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_file.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_panic.h>
#include <linux/export.h>
#include <reliefnt/framebuffer.h>
#include "drm_sysfs.h"

/** @brief Render the frozen console without taking any modeset or allocation locks. */
static void drm_panic(struct kmsg_dumper *dumper, struct kmsg_dump_detail *detail)
{
    if (detail->reason != KMSG_DUMP_PANIC) return;
    struct drm_plane *plane = container_of(dumper, struct drm_plane, kmsg_panic);
    const struct drm_plane_helper_funcs *helpers = plane->helper_private;
    struct drm_scanout_buffer sb = {};
    if (!plane->dev->registered || helpers->get_scanout_buffer(plane, &sb)) return;
    if (!sb.format || (sb.format->format != DRM_FORMAT_XRGB8888 &&
                       sb.format->format != DRM_FORMAT_ARGB8888)) return;
    if (!sb.set_pixel && (iosys_map_is_null(&sb.map[0]) || sb.width > sb.pitch[0] / 4)) return;
    for (u32 y = 0; y < sb.height; ++y) {
        u32 x, end;
        if (!framebuffer_panic_span(y, &x, &end)) continue;
        if (end > sb.width) end = sb.width;
        for (; x < end; ++x) {
            u32 pixel = 0xff000000u | framebuffer_get_pixel_public(x, y);
            if (sb.set_pixel) sb.set_pixel(&sb, x, y, pixel);
            else iosys_map_memcpy_to(&sb.map[0], (size_t)y * sb.pitch[0] + x * 4, &pixel, 4);
        }
    }
    if (helpers->panic_flush) helpers->panic_flush(plane);
}

bool drm_panic_is_enabled(struct drm_device *dev)
{
    struct drm_plane *p;
    list_for_each_entry(p, &dev->mode_config.plane_list, head)
        if (p->kmsg_panic.registered) return true;
    return false;
}
EXPORT_SYMBOL(drm_panic_is_enabled);

static int drm_panic_register(struct device *kdev)
{
    if (!kdev->devt) return 0;
    struct drm_minor *minor = dev_get_drvdata(kdev);
    if (!minor || minor->type != DRM_MINOR_PRIMARY) return 0;
    struct drm_plane *p;
    list_for_each_entry(p, &minor->dev->mode_config.plane_list, head) {
        if (!p->helper_private || !p->helper_private->get_scanout_buffer) continue;
        p->kmsg_panic.dump = drm_panic;
        p->kmsg_panic.max_reason = KMSG_DUMP_PANIC;
        kmsg_dump_register(&p->kmsg_panic);
    }
    return 0;
}

static void drm_panic_unregister(struct device *kdev)
{
    if (!kdev->devt) return;
    struct drm_minor *minor = dev_get_drvdata(kdev);
    if (!minor || minor->type != DRM_MINOR_PRIMARY) return;
    struct drm_plane *p;
    list_for_each_entry(p, &minor->dev->mode_config.plane_list, head)
        if (p->kmsg_panic.registered) kmsg_dump_unregister(&p->kmsg_panic);
}

static struct class_interface drm_panic_interface = {
    .add_dev = drm_panic_register, .remove_dev = drm_panic_unregister,
};

int drm_panic_init(void)
{
    drm_panic_interface.class = drm_class;
    return class_interface_register(&drm_panic_interface);
}

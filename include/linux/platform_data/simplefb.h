/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_PLATFORM_DATA_SIMPLEFB_H
#define _LINUX_PLATFORM_DATA_SIMPLEFB_H
#include <linux/fb.h>
#include <drm/drm_fourcc.h>

struct simplefb_platform_data {
    u32 width, height, stride;
    const char *format;
};

struct simplefb_format {
    const char *name;
    u32 bits_per_pixel;
    struct fb_bitfield red, green, blue, transp;
    u32 fourcc;
};

#define SIMPLEFB_FORMATS { \
    {"x8r8g8b8", 32, {16, 8, 0}, {8, 8, 0}, {0, 8, 0}, {0}, DRM_FORMAT_XRGB8888}, \
    {"x8b8g8r8", 32, {0, 8, 0}, {8, 8, 0}, {16, 8, 0}, {0}, DRM_FORMAT_XBGR8888}, \
    {"r8g8b8", 24, {16, 8, 0}, {8, 8, 0}, {0, 8, 0}, {0}, DRM_FORMAT_RGB888}, \
    {"r5g6b5", 16, {11, 5, 0}, {5, 6, 0}, {0, 5, 0}, {0}, DRM_FORMAT_RGB565}, \
    {"x1r5g5b5", 16, {10, 5, 0}, {5, 5, 0}, {0, 5, 0}, {0}, DRM_FORMAT_XRGB1555}, \
    {"x2r10g10b10", 32, {20, 10, 0}, {10, 10, 0}, {0, 10, 0}, {0}, DRM_FORMAT_XRGB2101010}, \
}
#endif

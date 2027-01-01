/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/firmware.h>
#include <reliefnt/kernel_file.h>
#include <reliefnt/heap.h>
#include <reliefnt/mm.h>
#include <reliefnt/export.h>
#include <linux/errno.h>
#define ZSTD_STATIC_LINKING_ONLY
#include "../../lib/decompress/zstd/zstd.h"

/** @brief Construct a bounded trusted directory path without accepting traversal.
 * @param name Relative caller name, required.
 * @param path Writable buffer with space for the directory, name and suffix.
 * @param end Receives the terminating NUL position for optional .zst append.
 * @return Zero or EINVAL/ENAMETOOLONG. Performs no allocation or filesystem I/O.
 */
static int firmware_path(const char *name, char *path, size_t *end)
{
    static const char directory[] = "/lib/firmware/";
    if (!name || !*name || *name == '/') return -EINVAL;
    size_t length = 0, component = 0;
    for (; length <= KERNEL_FIRMWARE_NAME_MAX; ++length) {
        unsigned char byte = name[length];
        if (!byte || byte == '/') {
            size_t count = length - component;
            if (!count || (count == 1 && name[component] == '.') ||
                (count == 2 && name[component] == '.' && name[component + 1] == '.'))
                return -EINVAL;
            component = length + 1;
            if (!byte) break;
        } else if (byte < 0x20 || byte == 0x7f || byte == '\\') {
            return -EINVAL;
        }
    }
    if (length > KERNEL_FIRMWARE_NAME_MAX) return -ENAMETOOLONG;
    __builtin_memcpy(path, directory, sizeof(directory) - 1);
    __builtin_memcpy(path + sizeof(directory) - 1, name, length + 1);
    *end = sizeof(directory) - 1 + length;
    return 0;
}

/** @brief Decode exactly one bounded Zstandard firmware frame into owned pages.
 * @param source Borrowed compressed bytes.
 * @param length Exact compressed length.
 * @param maximum Maximum decoded size validated by the request entry point.
 * @param out Required empty owned output, untouched on failure.
 * @return Zero or EBADMSG/EFBIG/ENOEXEC/ENOMEM with all partial memory released.
 * Static decoder workspace and the contiguous destination bound memory use
 * even for untrusted window sizes and unknown frame content sizes.
 */
static int firmware_decode(const void *source, size_t length, size_t maximum,
                             struct kernel_firmware *out)
{
    unsigned long long declared = ZSTD_getFrameContentSize(source, length);
    if (declared == ZSTD_CONTENTSIZE_ERROR) return -EBADMSG;
    if (declared != ZSTD_CONTENTSIZE_UNKNOWN && declared > maximum) return -EFBIG;
    if (!declared) return -ENOEXEC;
    size_t frame_size = ZSTD_findFrameCompressedSize(source, length);
    if (ZSTD_isError(frame_size) || frame_size != length) return -EBADMSG;
    size_t capacity = declared == ZSTD_CONTENTSIZE_UNKNOWN ? maximum : (size_t)declared;
    uint32_t pages = (uint32_t)((capacity + 4095u) / 4096u);
    uint64_t physical = mm_alloc_pages(pages);
    if (!physical) return -ENOMEM;
    void *destination = mm_phys_to_virt(physical);
    size_t workspace_size = ZSTD_estimateDCtxSize();
    void *workspace = destination ? kernel_malloc(workspace_size) : NULL;
    int rc = -ENOMEM;
    if (workspace) {
        ZSTD_DCtx *decoder = ZSTD_initStaticDCtx(workspace, workspace_size);
        if (decoder) {
            size_t decoded = ZSTD_decompressDCtx(decoder, destination, capacity, source, length);
            rc = ZSTD_isError(decoded) ?
                (ZSTD_getErrorCode(decoded) == ZSTD_error_dstSize_tooSmall ? -EFBIG : -EBADMSG) : 0;
            if (!rc && !decoded) rc = -ENOEXEC;
            if (!rc) *out = (struct kernel_firmware){destination, decoded, capacity};
        }
        kernel_free(workspace);
    }
    if (rc) mm_free_pages(physical, pages);
    return rc;
}

/** @copydoc kernel_firmware_request */
int kernel_firmware_request(struct vfs_namespace *ns, const char *name,
                             size_t maximum, struct kernel_firmware *out)
{
    if (!out) return -EINVAL;
    *out = (struct kernel_firmware){0};
    if (!maximum || maximum > KERNEL_FIRMWARE_MAX_BYTES) return -EINVAL;
    char path[sizeof("/lib/firmware/") + KERNEL_FIRMWARE_NAME_MAX + sizeof(".zst")];
    size_t end;
    int rc = firmware_path(name, path, &end);
    if (rc) return rc;
    const void *source = NULL;
    size_t length = 0;
    rc = vfs_kernel_read_file_bounded(ns, path, maximum, &source, &length);
    if (!rc) {
        if (!length) {
            vfs_kernel_file_free(source, length);
            return -ENOEXEC;
        }
        *out = (struct kernel_firmware){source, length, length};
        return 0;
    }
    if (rc != -ENOENT) return rc;
    __builtin_memcpy(path + end, ".zst", sizeof(".zst"));
    rc = vfs_kernel_read_file_bounded(ns, path, ZSTD_COMPRESSBOUND(maximum), &source, &length);
    if (!rc) rc = firmware_decode(source, length, maximum, out);
    vfs_kernel_file_free(source, length);
    return rc;
}

/** @copydoc kernel_firmware_release */
void kernel_firmware_release(struct kernel_firmware *firmware)
{
    if (!firmware) return;
    vfs_kernel_file_free(firmware->data, firmware->allocation_size);
    *firmware = (struct kernel_firmware){0};
}

EXPORT_SYMBOL(kernel_firmware_request);
EXPORT_SYMBOL(kernel_firmware_release);

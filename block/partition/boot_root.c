/* Linux root=PARTUUID selection, shared with the existing devfs UUID resolver. */
#include "internal.h"

/** @brief Decode one hexadecimal byte nibble, or reject non-UUID characters. */
static int hex_value(char value)
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

/** @brief Decode a complete nonzero UUID without publishing partial state. */
static int parse_identity(const char *text, size_t length, char canonical[37])
{
    if (length != 36) return -22;
    unsigned nonzero = 0;
    for (unsigned i = 0; i < 36;) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (text[i] != '-') return -22;
            canonical[i++] = '-';
            continue;
        }
        int high = hex_value(text[i]), low = hex_value(text[i + 1]);
        if (high < 0 || low < 0) return -22;
        static const char digits[] = "0123456789abcdef";
        canonical[i] = digits[high]; canonical[i + 1] = digits[low];
        nonzero |= (unsigned)((high << 4) | low);
        i += 2;
    }
    if (!nonzero) return -22;
    canonical[36] = 0;
    return 0;
}

/** @brief Resolve the last explicit root=PARTUUID selector through devfs.
 * @param cmdline Borrowed boot command line.
 * @param disk Resolved disk index. @param partition Resolved partition index.
 * @return Zero or a parser, lookup or ambiguity error. BSP boot context.
 */
int storage_boot_root_select(const char *cmdline, uint32_t *disk, int32_t *partition)
{
    const char *value = NULL;
    size_t length = 0;
    const char *cursor = cmdline;
    while (cursor && *cursor) {
        while (*cursor && (unsigned char)*cursor <= ' ') ++cursor;
        const char *start = cursor;
        while ((unsigned char)*cursor > ' ') ++cursor;
        if (cursor - start < 5 || __builtin_memcmp(start, "root=", 5)) continue;
        value = start + 5;
        length = (size_t)(cursor - value);
    }
    if (length != 45 || __builtin_memcmp(value, "PARTUUID=", 9)) return -EINVAL;
    char path[22 + 37] = "/dev/disk/by-partuuid/";
    int rc = parse_identity(value + 9, length - 9, path + 22);
    if (rc) return rc;
    char target[48];
    rc = storage_devlink_target(path, target);
    if (rc) return rc;
    if (__builtin_strncmp(target, "../../", 6)) return -EINVAL;
    rc = storage_parse_block_name(target + 6, disk, partition);
    if (rc) return rc;
    if (*partition < 0 || *disk >= g_install_disk_count || !g_install_disks[*disk].present)
        return -ENODEV;
    return 0;
}

/* SPDX-License-Identifier: Apache-2.0 */
/* Independent wire entries exercise the real directory and block paths. */
#define main storage_fixture_unused_main
#include "storage_mkdir_mount_test.c"
#undef main

/** @brief Decode an unaligned geometry field from the external formatter.
 * @param bytes Four readable little-endian bytes. @return Unsigned field value.
 */
static uint32_t wire32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
        (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

/** @brief Refresh the independently constructed three-entry wire checksum.
 * @param entries Writable 96-byte file, stream and name entry set.
 */
static void wire_checksum(uint8_t *entries)
{
    uint16_t checksum = 0;
    for (unsigned i = 0; i < 96; ++i) {
        if (i == 2 || i == 3) continue;
        checksum = (uint16_t)((checksum >> 1) | (checksum << 15));
        checksum = (uint16_t)(checksum + entries[i]);
    }
    entries[2] = (uint8_t)checksum;
    entries[3] = (uint8_t)(checksum >> 8);
}

/** @brief Exercise standard stream flags and upgrade pre-fix on-disk entries.
 * @param argc Three arguments.
 * @param argv Program, external formatter image and checked-image output.
 * @return Zero after directory enumeration, lookup, payload and writer checks.
 */
int main(int argc, char **argv)
{
    assert(argc == 3);
    FILE *file = fopen(argv[1], "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    long size = ftell(file);
    assert(size > 0);
    rewind(file);
    uint8_t *image = malloc((size_t)size);
    assert(image && fread(image, 1, (size_t)size, file) == (size_t)size);
    assert(!fclose(file));
    g_active_volume = &g_volumes[0];
    *g_active_volume = (struct storage_volume){
        .volume_id = 0, .exfat_sector_count = (uint64_t)size / 512u,
    };
    test_memory_bind(g_active_volume, image, (uint64_t)size);
    assert(!exfat_mount());
    g_storage.fs_ops = &storage_exfat_ops;

    uint32_t heap = wire32(image + 88), root = wire32(image + 96);
    uint32_t cluster_bytes = 512u << image[109];
    uint64_t root_offset = (uint64_t)heap * 512u +
        (uint64_t)(root - 2u) * cluster_bytes;
    uint8_t *directory = image + root_offset;
    unsigned end = 0;
    while (end < cluster_bytes && directory[end]) end += 32;
    assert(end + 128 <= cluster_bytes);

    uint32_t cluster;
    uint8_t nofat;
    assert(!exfat_allocate_clusters(1, &cluster, &nofat));
    assert(!exfat_write_fat(cluster, 0xffffffffu));
    uint64_t data_offset = (uint64_t)heap * 512u +
        (uint64_t)(cluster - 2u) * cluster_bytes;
    assert(data_offset < (uint64_t)size);
    image[data_offset] = 'Z';

    /* The one-character name X has the independent uppercase hash 0x002c. */
    static const uint8_t file_set[96] = {
        [0] = 0x85, [1] = 2, [4] = 0x20,
        [32] = 0xc0, [33] = 3, [35] = 1, [36] = 0x2c,
        [40] = 1, [56] = 1,
        [64] = 0xc1, [66] = 'X',
    };
    uint8_t *entries = directory + end;
    memcpy(entries, file_set, sizeof(file_set));
    for (unsigned i = 0; i < 4; ++i)
        entries[52 + i] = (uint8_t)(cluster >> (8u * i));
    entries[96] = 0;

    /* 1/3 come from conforming peers, 0/2 were emitted by older ReliefNT. */
    static const uint8_t readable_flags[] = {3, 1, 2, 0};
    for (unsigned i = 0; i < sizeof(readable_flags); ++i) {
        uint8_t flags = readable_flags[i];
        entries[33] = flags;
        wire_checksum(entries);
        uint8_t before_read[96];
        memcpy(before_read, entries, sizeof(before_read));
        exfat_cache_invalidate();
        /* Each external edit represents a fresh mount with fresh inode keys. */
        assert(!storage_inode_purge_volume(0));
        struct reliefos_dir_entry entry;
        assert(!exfat_iter_dir_entry(root, 0, 0, &entry));
        assert(!strcmp(entry.name, "X") && entry.type == RELIEFOS_FS_TYPE_FILE);
        assert(exfat_iter_dir_entry(root, 0, 1, &entry) == -2);
        struct storage_node node;
        struct exfat_dir_ref ref;
        assert(!exfat_find_in_dir_ref(root, 0, "X", &node, &ref));
        assert(node.size == 1 && node.first_cluster == cluster);
        assert(!!(node.flags & STORAGE_NODE_FLAG_EXFAT_NOFAT) == !!(flags & 2));
        char payload = 0;
        uint32_t read = 0;
        assert(!exfat_read_node(&node, 0, &payload, 1, &read));
        assert(read == 1 && payload == 'Z');
        assert(!memcmp(entries, before_read, sizeof(before_read)));
        assert(!exfat_update_entry_data(&ref, cluster, 1, !!(flags & 2)));
        assert(entries[33] == (uint8_t)(1u | (flags & 2u)));
    }

    /* A valid checksum must still accompany every accepted stream flag. */
    entries[2] ^= 1;
    exfat_cache_invalidate();
    struct reliefos_dir_entry entry;
    assert(exfat_iter_dir_entry(root, 0, 0, &entry) == -5);
    wire_checksum(entries);
    exfat_cache_invalidate();

    struct exfat_dir_ref created;
    assert(!exfat_create_entry(root, 0, NULL, "Y", 0, 0, 0, 0, &created));
    uint8_t *created_stream = directory + (created.first_entry + 1u) * 32u;
    assert(created_stream[0] == 0xc0 && created_stream[1] == 1);
    assert(!exfat_iter_dir_entry(root, 0, 1, &entry));
    assert(!strcmp(entry.name, "Y"));
    file = fopen(argv[2], "wb");
    assert(file && fwrite(image, 1, (size_t)size, file) == (size_t)size);
    assert(!fclose(file));
    assert(!storage_inode_purge_volume(0));
    test_memory_release(g_active_volume);
    puts("PASS exFAT streams: standard 1/3 and legacy 0/2 flags, enumeration, lookup, payload, migration, checksum and empty-file creation");
    return 0;
}

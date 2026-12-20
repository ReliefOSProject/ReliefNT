/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <reliefnt/firmware.h>
#include <reliefnt/kernel_file.h>
#include <reliefnt/heap.h>
#include <reliefnt/mm.h>
#include <linux/errno.h>

static const void *raw_bytes, *compressed_bytes;
static size_t raw_size, compressed_size;
static bool raw_present;
static int raw_error, compressed_error, fail_after = -1;
static unsigned reads, live_pages, live_heap;
static struct { uint64_t address; uint32_t pages; } allocations[8];

/** @brief Admit one deterministic host allocation or inject exhaustion.
 * @return True while the selected allocation budget remains available.
 */
static bool allocation_allowed(void)
{
    if (!fail_after) return false;
    if (fail_after > 0) --fail_after;
    return true;
}

/** @brief Model exact page-run ownership with allocator fault injection.
 * @param pages Required contiguous page count.
 * @return Host pointer encoded as physical memory, or zero on exhaustion.
 */
uint64_t mm_alloc_pages(uint32_t pages)
{
    assert(pages);
    if (!allocation_allowed()) return 0;
    void *data = aligned_alloc(4096, (size_t)pages * 4096);
    assert(data);
    for (size_t i = 0; i < 8; ++i) {
        if (allocations[i].address) continue;
        allocations[i].address = (uintptr_t)data;
        allocations[i].pages = pages;
        ++live_pages;
        return (uintptr_t)data;
    }
    abort();
}

/** @brief Verify each page release uses the original allocation size.
 * @param physical Original host page-run identity.
 * @param pages Expected exact page count.
 */
void mm_free_pages(uint64_t physical, uint32_t pages)
{
    for (size_t i = 0; i < 8; ++i) {
        if (allocations[i].address != physical) continue;
        assert(allocations[i].pages == pages);
        allocations[i].address = 0;
        --live_pages;
        free((void *)(uintptr_t)physical);
        return;
    }
    abort();
}

/** @brief Translate a fixture physical pointer.
 * @param physical Host address encoded as a physical address.
 * @return Its borrowed host alias.
 */
void *mm_phys_to_virt(uint64_t physical)
{
    return (void *)(uintptr_t)physical;
}

/** @brief Translate a fixture host alias.
 * @param address Borrowed host pointer.
 * @return Its fixture physical identity.
 */
uint64_t mm_virt_to_phys(const void *address)
{
    return (uintptr_t)address;
}

/** @brief Allocate the production decoder workspace with injected failures.
 * @param size Requested heap bytes.
 * @return Owned aligned workspace or NULL.
 */
void *kernel_malloc(size_t size)
{
    if (!allocation_allowed()) return NULL;
    void *result = calloc(1, size);
    assert(result);
    ++live_heap;
    return result;
}

/** @brief Retire a decoder workspace and account its ownership.
 * @param memory Original workspace or NULL.
 */
void kernel_free(void *memory)
{
    if (memory) --live_heap;
    free(memory);
}

/** @brief Model captured VFS reads while enforcing the production size bound.
 * @param ns Expected explicit namespace identity.
 * @param name Required final firmware path.
 * @param limit File-size limit enforced before page allocation.
 * @param data Receives owned pages or NULL.
 * @param length Receives exact observed size or zero.
 * @return Zero or the selected filesystem/allocation/bounds failure.
 */
int vfs_kernel_read_file_bounded(struct vfs_namespace *ns, const char *name,
                                 size_t limit, const void **data, size_t *length)
{
    ++reads;
    assert(ns == (struct vfs_namespace *)(uintptr_t)1);
    *data = NULL;
    *length = 0;
    bool compressed = !strcmp(name, "/lib/firmware/intel/test.ucode.zst");
    assert(compressed || !strcmp(name, "/lib/firmware/intel/test.ucode"));
    int rc = compressed ? compressed_error : raw_error;
    if (rc) return rc;
    if (!compressed && !raw_present) return -ENOENT;
    const void *source = compressed ? compressed_bytes : raw_bytes;
    size_t size = compressed ? compressed_size : raw_size;
    if (size > limit) return -EFBIG;
    uint64_t physical = mm_alloc_pages(size ? (uint32_t)((size + 4095) / 4096) : 1);
    if (!physical) return -ENOMEM;
    memcpy(mm_phys_to_virt(physical), source, size);
    *data = mm_phys_to_virt(physical);
    *length = size;
    return 0;
}

/** @brief Release VFS or decoded pages with matching allocation accounting.
 * @param data Owned optional page buffer.
 * @param length Original observed size or decoder allocation bound.
 */
void vfs_kernel_file_free(const void *data, size_t length)
{
    if (data) mm_free_pages(mm_virt_to_phys(data), length ? (uint32_t)((length + 4095) / 4096) : 1);
}

/** @brief Read one encoder-produced host fixture.
 * @param path Required host path.
 * @param size Receives its exact byte count.
 * @return Owned bytes, terminated only by the returned length.
 */
static void *read_fixture(const char *path, size_t *size)
{
    FILE *stream = fopen(path, "rb");
    assert(stream && !fseek(stream, 0, SEEK_END));
    long length = ftell(stream);
    assert(length > 0 && !fseek(stream, 0, SEEK_SET));
    void *bytes = malloc((size_t)length * 2);
    assert(bytes && fread(bytes, 1, (size_t)length, stream) == (size_t)length);
    assert(!fclose(stream));
    *size = (size_t)length;
    return bytes;
}

/** @brief Execute the loader and check failure ownership or successful content.
 * @param maximum Requested decoded bound.
 * @param expected Expected negative errno or zero.
 */
static void request(size_t maximum, int expected)
{
    struct kernel_firmware firmware = {0};
    int rc = kernel_firmware_request((struct vfs_namespace *)(uintptr_t)1,
                                      "intel/test.ucode", maximum, &firmware);
    assert(rc == expected);
    if (rc) assert(!firmware.data && !firmware.size && !firmware.allocation_size);
    else {
        assert(firmware.size == raw_size && !memcmp(firmware.data, raw_bytes, raw_size));
        assert(live_pages == 1 && !live_heap);
    }
    kernel_firmware_release(&firmware);
    kernel_firmware_release(&firmware);
    assert(!firmware.data && !firmware.size && !live_pages && !live_heap);
}

/** @brief Validate names, fallback policy, frame integrity and allocation failures.
 * @param argc Expected source and two compressed fixture arguments.
 * @param argv Host-generated known/unknown-size Zstandard fixtures.
 * @return Zero after every real decoder and ownership assertion passes.
 */
int main(int argc, char **argv)
{
    assert(argc == 4);
    raw_bytes = read_fixture(argv[1], &raw_size);
    raw_present = true;
    request(raw_size, 0);
    request(raw_size - 1, -EFBIG);
    request(0, -EINVAL);
    request((size_t)KERNEL_FIRMWARE_MAX_BYTES + 1, -EINVAL);
    unsigned before = reads;
    const char *invalid[] = {NULL, "", "/test", ".", "..", "intel/../test", "intel/./test",
                              "intel//test", "intel/", "intel/te\nst", "intel\\test"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        struct kernel_firmware firmware = {0};
        assert(kernel_firmware_request(NULL, invalid[i], 4096, &firmware) == -EINVAL);
        assert(!firmware.data && reads == before);
    }
    char long_name[KERNEL_FIRMWARE_NAME_MAX + 2];
    memset(long_name, 'a', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = 0;
    struct kernel_firmware firmware = {0};
    assert(kernel_firmware_request(NULL, long_name, 4096, &firmware) == -ENAMETOOLONG);
    assert(reads == before);
    raw_error = -EACCES;
    request(raw_size, -EACCES);
    assert(reads == before + 1);
    raw_error = 0;
    raw_size = 0;
    request(4096, -ENOEXEC);
    raw_size = 8192;
    raw_present = false;
    for (int frame = 2; frame < argc; ++frame) {
        void *bytes = read_fixture(argv[frame], &compressed_size);
        compressed_bytes = bytes;
        size_t full = compressed_size;
        request(raw_size, 0);
        request(raw_size + 4096, 0);
        request(raw_size - 1, -EFBIG);
        for (int budget = 0; budget < 4; ++budget) {
            fail_after = budget;
            request(raw_size, budget < 3 ? -ENOMEM : 0);
            fail_after = -1;
        }
        for (size_t size = 0; size < full; ++size) {
            compressed_size = size;
            request(raw_size, -EBADMSG);
        }
        compressed_size = full;
        ((uint8_t *)bytes)[full - 1] ^= 0x80;
        request(raw_size, -EBADMSG);
        ((uint8_t *)bytes)[full - 1] ^= 0x80;
        memcpy((uint8_t *)bytes + full, bytes, full);
        compressed_size = full * 2;
        request(raw_size, -EBADMSG);
        compressed_size = full;
        free(bytes);
    }
    compressed_error = -ENOENT;
    request(raw_size, -ENOENT);
    free((void *)raw_bytes);
    kernel_firmware_release(NULL);
    puts("firmware loader: bounds, fallback, frames, checksum, allocation and ownership passed");
    return 0;
}

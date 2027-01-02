/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/completion.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/statfs.h>
#include <linux/time.h>
#include <reliefnt/console.h>
#include <reliefnt/devfs.h>
#include <reliefnt/lock.h>
#include <reliefnt/mm.h>
#include <reliefnt/mount.h>
#include <reliefnt/page_cache.h>
#include <reliefnt/storage_context.h>
#include <reliefnt/syscall.h>
#include <reliefnt/tmpfs.h>
#include "../../block/blk-mq.h"
#include "../../block/core/storage_core_api.h"
#include "../../block/device/internal.h"
#include "../../block/partitions/internal.h"
#include "../../fs/devfs/internal.h"
#include "../../fs/ext_common/internal.h"
#include "../../fs/fs_internal.h"
#include "../../fs/operations.h"
#include "../../fs/vfs/mount_internal.h"

static unsigned live_pages;
static unsigned execution_depth;

void *kernel_malloc(size_t size) { return calloc(1, size); }
void kernel_free(void *ptr) { free(ptr); }
uint64_t mm_alloc_pages(uint32_t count)
{
    void *page = aligned_alloc(PAGE_SIZE, (size_t)count * PAGE_SIZE);
    assert(page);
    live_pages += count;
    return (uintptr_t)page;
}
uint64_t mm_alloc_page(void) { return mm_alloc_pages(1); }
void mm_free_pages(uint64_t page, uint32_t count)
{
    assert(live_pages >= count);
    live_pages -= count;
    free((void *)(uintptr_t)page);
}
void mm_free_page(uint64_t page) { mm_free_pages(page, 1); }
void *mm_phys_to_virt(uint64_t page) { return (void *)(uintptr_t)page; }
uint64_t mm_total_memory_kib(void) { return 65536; }
uint64_t mm_virt_to_phys(const void *address) { return (uintptr_t)address; }
uint32_t sched_current_pid(void) { return 0; }
uint64_t time_uptime_ms(void) { return 0; }
uint64_t time_ticks(void) { return 0; }

void kernel_execution_lock_irqsave(uint64_t *flags) { *flags = execution_depth++; }
void kernel_execution_unlock_irqrestore(uint64_t flags) { assert(execution_depth && --execution_depth == flags); }
bool kernel_execution_is_outermost(void) { return execution_depth == 1; }

/* No file is mapped into a task address space in this fixture. Native disk
 * caches still perform their own reads and writes. */
int page_cache_has_inode(const struct storage_node *node)
{ assert(node); return 0; }
void page_cache_forget_node(const struct storage_node *node) { assert(page_cache_has_inode(node) == 0); }
void page_cache_forget_volume(uint32_t volume) { (void)volume; }
void page_cache_invalidate_node(const struct storage_node *node) { page_cache_forget_node(node); }
void page_cache_invalidate_volume(uint32_t volume) { page_cache_forget_volume(volume); }
void page_cache_resize_node(const struct storage_node *node, uint64_t old_size, uint64_t new_size)
{ (void)old_size; (void)new_size; page_cache_forget_node(node); }
void page_cache_read_overlay(const struct storage_node *node, uint64_t offset, void *out, uint32_t bytes)
{ (void)offset; (void)out; (void)bytes; assert(page_cache_has_inode(node) == 0); }
void page_cache_write_update(const struct storage_node *node, uint64_t offset, const void *src, uint32_t bytes)
{ (void)offset; (void)src; (void)bytes; assert(page_cache_has_inode(node) == 0); }
void page_cache_invalidate_data(const struct storage_node *node, uint64_t offset, uint64_t bytes)
{ (void)offset; (void)bytes; assert(page_cache_has_inode(node) == 0); }
void sched_truncate_file_mappings(const struct storage_node *node, uint64_t size)
{ (void)size; assert(page_cache_has_inode(node) == 0); }

#define UNUSED(name) name __attribute__((unused))
#define UNREACHED(type, name, args) type name args { assert(!#name); abort(); }
UNREACHED(int, storage_init_fs_context, (struct fs_context *UNUSED(fc)))
UNREACHED(void, blk_mq_submit_bio, (struct bio *UNUSED(bio)))
UNREACHED(int, blk_publish_partition_table, (const struct install_disk_state *UNUSED(disk),
                                             const struct disk_block_partition_cache *UNUSED(cache)))
UNREACHED(int, device_match_devt, (struct device *UNUSED(dev), const void *UNUSED(data)))
UNREACHED(struct device *, class_find_device, (const struct class *UNUSED(class), const struct device *UNUSED(start),
                                              const void *UNUSED(data), device_match_t UNUSED(match)))
UNREACHED(void *, xa_load, (struct xarray *UNUSED(table), unsigned long UNUSED(index)))
UNREACHED(void, put_device, (struct device *UNUSED(dev)))
UNREACHED(int, storage_devfs_readdir_node, (const struct storage_node *UNUSED(node), uint64_t *UNUSED(cursor),
                                           struct reliefos_dir_entry *UNUSED(entry)))
UNREACHED(void, syscall_mm_writeprotect_file, (uint32_t UNUSED(volume), const struct storage_node *UNUSED(node),
                                              uint64_t UNUSED(start), uint64_t UNUSED(end)))
UNREACHED(void, page_cache_zero_range, (const struct storage_node *UNUSED(node), uint64_t UNUSED(offset),
                                       uint64_t UNUSED(bytes)))
/* This fixture mounts block images through the VFS without a task descriptor table. */
UNREACHED(int, get_unused_fd_flags, (unsigned int UNUSED(flags)))
UNREACHED(void, put_unused_fd, (unsigned int UNUSED(fd)))
UNREACHED(void, fd_install, (unsigned int UNUSED(fd), struct file *UNUSED(file)))
UNREACHED(struct fd, fdget, (unsigned int UNUSED(fd)))
#undef UNREACHED
#undef UNUSED

const struct class block_class = { .name = "block" };

void console_log(enum console_log_level level, const char *fmt, ...)
{
    (void)level;
    va_list arguments;
    va_start(arguments, fmt);
    vfprintf(stderr, fmt, arguments);
    va_end(arguments);
}

void mutex_lock(struct mutex *lock)
{
    assert(!atomic_long_read(&lock->owner));
    atomic_long_set(&lock->owner, 1);
}

void mutex_unlock(struct mutex *lock)
{
    assert(atomic_long_read(&lock->owner) == 1);
    atomic_long_set(&lock->owner, 0);
}

uint32_t page_cache_read_prefix(const struct storage_node *node, uint64_t offset, void *out,
                                uint32_t len, uint32_t *miss)
{
    (void)offset;
    (void)out;
    assert(!page_cache_has_inode(node));
    *miss = len;
    return 0;
}

uint32_t page_cache_read_window(const struct storage_node *node, uint64_t offset, uint64_t *start)
{
    assert(!page_cache_has_inode(node));
    *start = offset;
    return 0;
}

void page_cache_store_neighbors(const struct storage_node *node, uint64_t start, const void *data,
                                uint32_t len, uint64_t offset)
{ (void)start; (void)data; (void)len; (void)offset; page_cache_forget_node(node); }

void page_cache_store_read(const struct storage_node *node, uint64_t offset, const void *data, uint32_t len)
{ (void)offset; (void)data; (void)len; page_cache_forget_node(node); }

int page_cache_writeback(uint32_t volume, const struct storage_node *node, uint64_t start, uint64_t end,
                         uint32_t budget, const struct page_cache_writeback_ops *ops, void *context)
{
    (void)volume;
    (void)node;
    (void)start;
    (void)end;
    (void)budget;
    (void)ops;
    (void)context;
    return 0;
}

/* Model only the driver-core file wrapper. The real registry keeps the exact
 * block token alive until the filesystem drops its file. */
struct file *bdev_file_open_by_dev(dev_t dev, blk_mode_t mode, void *holder,
                                   const struct blk_holder_ops *hops)
{
    assert(mode == BLK_OPEN_READ && !holder && !hops);
    struct block_device_ref ref = {0};
    int rc = block_device_get(new_encode_dev(dev), &ref);
    if (rc) return ERR_PTR(rc);
    struct file *file = calloc(1, sizeof(*file));
    assert(file);
    file->private_data = ref.device;
    return file;
}

struct block_device *file_bdev(struct file *file) { return file->private_data; }

void fput(struct file *file)
{
    struct block_device_ref ref = { .device = file_bdev(file) };
    block_device_put(&ref);
    free(file);
}

void complete(struct completion *done) { ++done->done; }
void wait_for_completion(struct completion *done) { assert(done->done == 1); --done->done; }
void blk_mq_wait_for_io(struct bio *bio, struct completion *done)
{ assert(bio->completed); wait_for_completion(done); }
void blk_mq_exit_hctxs(struct request_queue *queue) { assert(queue && !queue->tag_set); }
void blk_drop_partitions(struct gendisk *disk) { assert(disk && !disk->open_partitions); }
void device_del(struct device *device) { device->kobj.state_in_sysfs = 0; }
void disk_release(struct gendisk *disk) { assert(!disk_storage(disk->part0)->references); }

int time_clock_get(int32_t clock, struct linux_timespec *out)
{
    assert(clock == LINUX_CLOCK_REALTIME);
    *out = (struct linux_timespec){1234, 0};
    return 0;
}

static void test_tmpfs_mount(void)
{
    struct mount *mount = NULL;
    struct mnt_namespace ns = {0};
    struct path root = {0}, file = {0}, held = {0};
    assert(storage_new_tmpfs_mount("test", 0, "size=invalid", 0, 0, &mount) == -EINVAL);
    assert(!mount);
    assert(!storage_new_tmpfs_mount("test source", MS_NOATIME, "size=4k,nr_inodes=2,mode=0750",
                                    123, 456, &mount));
    assert(!vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns, &root));

    struct kstat status;
    assert(!vfs_path_stat(&root, &status));
    assert((status.mode & 0777) == 0750 && __kuid_val(status.uid) == 123 && __kgid_val(status.gid) == 456);
    struct kstatfs capacity;
    assert(!vfs_path_statfs(&root, &capacity));
    assert(capacity.f_bsize == PAGE_SIZE && capacity.f_blocks == 1 && capacity.f_bfree == 1);
    assert(capacity.f_files == 2 && capacity.f_ffree == 1);

    const struct reliefos_permissions permissions = {0600, 123, 456};
    assert(!vfs_path_create_node(&root, "payload", S_IFREG, &permissions, NULL, &file));
    assert(vfs_path_create_node(&root, "over-quota", S_IFREG, &permissions, NULL, &held) == -ENOSPC);
    uint32_t written;
    assert(!vfs_path_write(&file, 0, "stored", 6, &written) && written == 6);
    assert(vfs_path_write(&file, PAGE_SIZE, "x", 1, &written) == -ENOSPC && !written);
    assert(!vfs_path_statfs(&root, &capacity) && !capacity.f_bfree && !capacity.f_ffree);

    assert(!vfs_path_lookup_child(&root, "payload", &held));
    assert(!vfs_path_remove(&ns, &file, false));
    vfs_path_put(&file);
    assert(vfs_path_lookup_child(&root, "payload", &file) == -ENOENT);
    char buffer[8] = {0};
    uint32_t read;
    assert(!vfs_path_read(&held, 0, buffer, sizeof(buffer), &read));
    assert(read == 6 && !memcmp(buffer, "stored", 6));
    vfs_path_put(&held);
    assert(!vfs_path_statfs(&root, &capacity) && capacity.f_bfree == 1 && capacity.f_ffree == 1);

    uint32_t id = vfs_path_node(&root)->volume_id;
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns));
    assert(!storage_mounted_volume(id) && !live_pages);
    assert(!storage_new_tmpfs_mount("new", MS_RDONLY, "size=4k", 0, 0, &mount));
    assert(!vfs_mount_detached_root(mount, &root));
    assert(vfs_path_node(&root)->volume_id == id);
    assert(vfs_path_create_node(&root, "readonly", S_IFREG, &permissions, NULL, &file) == -EROFS);
    vfs_path_put(&root);
    vfs_mount_put(mount);
    assert(!storage_mounted_volume(id));
}

struct test_image {
    uint8_t *bytes;
    size_t size;
    unsigned int reads;
    unsigned int writes;
};

static void image_submit(struct bio *bio)
{
    struct test_image *image = bio->bi_bdev->bd_disk->private_data;
    if (bio_op(bio) == REQ_OP_FLUSH) {
        assert(!bio->bi_iter.bi_size);
        bio_endio(bio);
        return;
    }
    size_t offset = bio->bi_iter.bi_sector * SECTOR_SIZE;
    assert(bio->bi_vcnt == 1 && offset <= image->size && bio->bi_iter.bi_size <= image->size - offset);
    if (bio_op(bio) == REQ_OP_READ) {
        memcpy(bvec_virt(bio->bi_io_vec), image->bytes + offset, bio->bi_iter.bi_size);
        ++image->reads;
    } else {
        assert(bio_op(bio) == REQ_OP_WRITE && !bdev_read_only(bio->bi_bdev));
        memcpy(image->bytes + offset, bvec_virt(bio->bi_io_vec), bio->bi_iter.bi_size);
        ++image->writes;
    }
    bio_endio(bio);
}

static void publish_image(struct disk_storage *storage, struct test_image *image, bool optical, bool readonly)
{
    static const struct block_device_operations ops = { .submit_bio = image_submit };
    unsigned int block_size = optical ? 2048 : SECTOR_SIZE;
    dev_t device = MKDEV(optical ? 11 : 8, 0);
    *storage = (struct disk_storage){
        .info = { .device = new_encode_dev(device), .blocks = image->size / block_size,
                  .block_size = block_size, .max_blocks = 128,
                  .flags = (optical ? BLOCK_DEVICE_OPTICAL : 0) |
                           (readonly ? BLOCK_DEVICE_READ_ONLY : 0), .transport = BLOCK_TRANSPORT_USB },
        .disk = { .part0 = &storage->part0.bdev, .queue = &storage->queue, .diskseq = 1,
                  .disk_name = "mount-test", .fops = &ops, .private_data = image },
        .queue = { .limits = { .logical_block_size = block_size } },
        .part0 = { .bdev = { .bd_dev = device, .bd_nr_sectors = image->size / SECTOR_SIZE,
                            .bd_disk = &storage->disk, .bd_queue = &storage->queue } },
        .lookup_generation = 1,
        .references = 1,
    };
    if (readonly) bdev_set_flag(storage->disk.part0, BD_READ_ONLY);
    disk_to_dev(&storage->disk)->kobj.state_in_sysfs = 1;
    assert(!block_publish_disk(storage->disk.part0));
    set_bit(GD_ADDED, &storage->disk.state);
}

static void check_file(const struct path *root, const char *name, const char *contents)
{
    struct path file = {0};
    char buffer[32];
    uint32_t read;
    assert(!vfs_path_lookup_child(root, name, &file));
    assert(!vfs_path_read(&file, 0, buffer, sizeof(buffer), &read));
    assert(read == strlen(contents) && !memcmp(buffer, contents, read));
    vfs_path_put(&file);
}

static void write_files(struct mnt_namespace *ns, const struct path *root)
{
    const struct reliefos_permissions mode = {0600, 0, 0};
    struct path file = {0};
    uint32_t written, read;
    assert(!vfs_path_create_node(root, "newfile", S_IFREG, &mode, NULL, &file));
    assert(!vfs_path_write(&file, 0, "new contents", 12, &written) && written == 12);
    assert(!vfs_path_truncate(&file, 3));
    assert(!vfs_path_sync(&file, false, false));
    assert(!vfs_path_rename(ns, &file, root, "saved"));
    vfs_path_put(&file);
    assert(vfs_path_lookup_child(root, "newfile", &file) == -ENOENT);
    check_file(root, "saved", "new");

    assert(!vfs_path_create_node(root, "held", S_IFREG, &mode, NULL, &file));
    assert(!vfs_path_write(&file, 4095, "tail", 4, &written) && written == 4);
    assert(!vfs_path_remove(ns, &file, false));
    struct path missing = {0};
    assert(vfs_path_lookup_child(root, "held", &missing) == -ENOENT);
    char buffer[8];
    assert(!vfs_path_read(&file, 4093, buffer, sizeof(buffer), &read));
    assert(read == 6 && !memcmp(buffer, "\0\0tail", 6));
    vfs_path_put(&file);
    assert(!vfs_path_sync(root, true, false));
}

static void check_ext_device(const struct path *root, const char *name, umode_t type,
                             uint32_t packed_device)
{
    struct path file = {0};
    struct kstat stat;
    assert(!vfs_path_lookup_child(root, name, &file));
    assert(!vfs_path_stat(&file, &stat));
    assert((stat.mode & S_IFMT) == type && new_encode_dev(stat.rdev) == packed_device);
    vfs_path_put(&file);
}

static void check_iso_extent(const struct path *root)
{
    struct path file = {0};
    char data[4096];
    uint32_t bytes;
    assert(!vfs_path_lookup_child(root, "payload.bin", &file));
    assert(!vfs_path_read(&file, 2047, data, sizeof(data), &bytes) && bytes == sizeof(data));
    for (uint32_t i = 0; i < bytes; ++i) assert(data[i] == (2047 + i) / 2048);
    vfs_path_put(&file);
}

static void unmount_image(struct mnt_namespace *ns, struct path *root)
{
    uint32_t id = vfs_path_node(root)->volume_id;
    vfs_path_put(root);
    assert(!vfs_namespace_destroy(ns));
    if (vfs_reclaim_pending()) assert(vfs_reclaim_mounts(UINT32_MAX) == 1);
    assert(!storage_mounted_volume(id));
}

static void test_disk_mount(const char *type, const char *path, const char *output)
{
    const bool optical = !strcmp(type, "iso9660");
    const bool fat = !strcmp(type, "vfat") || !strcmp(type, "exfat");
    const struct storage_filesystem_ops *ops = &storage_ext_ops;
    if (optical) ops = &storage_iso_ops;
    else if (!strcmp(type, "vfat")) ops = &storage_fat_ops;
    else if (!strcmp(type, "exfat")) ops = &storage_exfat_ops;
    struct block_filesystem fs = {
        .type = { .name = type, .fs_flags = FS_REQUIRES_DEV, .init_fs_context = storage_init_fs_context },
        .storage = ops,
    };
    assert(!register_filesystem(&fs.type));

    FILE *input = fopen(path, "rb");
    assert(input && !fseek(input, 0, SEEK_END));
    long length = ftell(input);
    assert(length > 0 && length % (optical ? 2048 : SECTOR_SIZE) == 0);
    rewind(input);
    struct test_image image = { .size = (size_t)length, .bytes = malloc((size_t)length) };
    assert(image.bytes && fread(image.bytes, 1, image.size, input) == image.size);
    assert(!fclose(input));
    struct disk_storage disk;
    publish_image(&disk, &image, optical, !output);

    struct storage_node device = {0};
    assert(!storage_bdev_node(disk.disk.part0, &device));
    struct fs_mount_request request = { .source_node = &device };
    struct mount *mount = NULL;
    if (!output) {
        assert(storage_block_get_tree(type, &request, &mount) == (optical ? 0 : -EROFS));
        vfs_mount_put(mount);
        if (vfs_reclaim_pending()) assert(vfs_reclaim_mounts(UINT32_MAX) == 1);
    } else {
        assert(!storage_block_get_tree(type, &request, &mount));
        struct mnt_namespace writable = {0};
        struct path root = {0};
        assert(!vfs_namespace_init(&writable, mount));
        vfs_mount_put(mount);
        assert(!vfs_namespace_root(&writable, &root));
        write_files(&writable, &root);
        if (!fat) {
            const struct reliefos_permissions mode = {0640, 1901, 2901};
            struct path entry = {0};
            assert(!vfs_path_create_device(&root, "new-wide-block", S_IFBLK, &mode, 0xabcabcde, &entry));
            vfs_path_put(&entry);
            assert(!vfs_path_create_node(&root, "link", S_IFLNK, &mode, "saved", &entry));
            vfs_path_put(&entry);
        }
        unmount_image(&writable, &root);
        assert(image.writes > 0);
    }
    request.flags = MS_RDONLY | MS_NOATIME;
    request.options = fat ? "uid=42,gid=43,dmask=027" : "";
    assert(!storage_block_get_tree(type, &request, &mount));

    struct mnt_namespace ns = {0};
    struct path root = {0}, child = {0};
    assert(!vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns, &root));
    struct kstatfs statfs;
    assert(!vfs_path_statfs(&root, &statfs) && (statfs.f_flags & MS_RDONLY));
    assert(statfs.f_bsize > 0 && statfs.f_blocks > 0 && image.reads > 0);
    const struct reliefos_permissions mode = {0600, 0, 0};
    assert(vfs_path_create_node(&root, "forbidden", S_IFREG, &mode, NULL, &child) == -EROFS);
    if (fat) {
        struct kstat stat;
        assert(!vfs_path_stat(&root, &stat));
        assert(__kuid_val(stat.uid) == 42 && __kgid_val(stat.gid) == 43);
        assert((stat.mode & 0777) == 0750);
    } else {
        check_file(&root, "payload", "stored");
        if (optical) check_iso_extent(&root);
        else {
            check_ext_device(&root, "legacy-char", S_IFCHR, 0x103);
            check_ext_device(&root, "wide-existing-block", S_IFBLK, 0xabcabcde);
            if (output) {
                check_ext_device(&root, "new-wide-block", S_IFBLK, 0xabcabcde);
                struct path link = {0}, saved = {0};
                assert(!vfs_path_lookup(&ns, &root, &root, "link", VFS_LOOKUP_FOLLOW, &link));
                assert(!vfs_path_lookup_child(&root, "saved", &saved) && vfs_path_equal(&link, &saved));
                vfs_path_put(&saved);
                vfs_path_put(&link);
            }
        }
    }
    if (output) check_file(&root, "saved", "new");

    unmount_image(&ns, &root);
    del_gendisk(&disk.disk);
    put_disk(&disk.disk);
    assert(!disk.references && !unregister_filesystem(&fs.type));
    if (output) {
        FILE *result = fopen(output, "wb");
        assert(result && fwrite(image.bytes, 1, image.size, result) == image.size);
        assert(!fclose(result));
    }
    free(image.bytes);
    if (!fat && !optical) {
        assert(!storage_ext4_cache_release());
        assert(!ext2_cache_release());
    }
    assert(!live_pages);
    printf("PASS %s native mount, %s and block lifetime\n", type,
           output ? "write, sync, remount and read-only policy" : "read-only policy");
}

int main(int argc, char **argv)
{
    if (argc == 3 || argc == 4) {
        test_disk_mount(argv[1], argv[2], argc == 4 ? argv[3] : NULL);
        return 0;
    }
    assert(argc == 1);
    test_tmpfs_mount();
    puts("PASS native tmpfs mount, quota rollback, retained unlinked inode and mount reuse");
}

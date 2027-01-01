// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/bio.h>
#include <linux/completion.h>
#include <linux/io.h>
#include <reliefnt/lock.h>
#include <reliefnt/page_cache.h>
#include <reliefnt/storage_cache.h>
#include <reliefnt/storage_context.h>
#include "../../block/blk-mq.h"
#include "../../block/core/storage_internal.h"
#include "../../block/device/internal.h"
#include "../../drivers/storage/ide/storage_ide.h"

static struct disk_storage ide_disk, fault_disk;
static struct ide_device_info ide = {
    .present = 1, .command_base = 0x1f0, .control_base = 0x3f6,
};
static unsigned commands, last_command, transport_calls, execution_depth;
static bool transport_locked;
static int transport_result, admission_result;
static uint8_t port_status = 0x40;
static uint8_t module_buffer[512], media[512];
static void *bounce_buffer;
static bool allocation_fails;

void *kernel_malloc(size_t size)
{
    assert(size == sizeof(module_buffer) && !bounce_buffer);
    if (allocation_fails)
        return NULL;
    bounce_buffer = malloc(size);
    return bounce_buffer;
}

void kernel_free(void *pointer)
{
    if (pointer) {
        assert(pointer == bounce_buffer);
        free(pointer);
        bounce_buffer = NULL;
    }
}

uint64_t mm_virt_to_phys(const void *pointer)
{
    return pointer == module_buffer ? 0 : (uintptr_t)pointer;
}

uint32_t sched_current_pid(void) { return 1; }
struct task_struct *sched_current_task(void) { return NULL; }
uint64_t time_uptime_ms(void) { return 0; }

void storage_filesystem_cache_event_device(const struct block_device *device,
                                           uint64_t sector, uint32_t count, bool raw)
{
    assert(device == fault_disk.disk.part0 && sector == 0 && count == 1 && raw);
}

uint8_t inb(uint16_t port)
{
    assert(port == ide.command_base + 7 || port == ide.control_base);
    return port_status;
}

void outb(uint8_t value, uint16_t port)
{
    assert(port == ide.command_base + 6 || port == ide.command_base + 7);
    if (port == ide.command_base + 7) {
        ++commands;
        last_command = value;
    }
}

void kernel_execution_lock_irqsave(uint64_t *flags)
{
    *flags = execution_depth++;
}

void kernel_execution_unlock_irqrestore(uint64_t flags)
{
    assert(execution_depth == flags + 1);
    execution_depth = flags;
}

bool kernel_execution_is_outermost(void) { return execution_depth == 1; }

void mutex_lock(struct mutex *lock)
{
    assert(lock == &storage_transport_lock && !transport_locked);
    transport_locked = true;
}

void mutex_unlock(struct mutex *lock)
{
    assert(lock == &storage_transport_lock && transport_locked);
    transport_locked = false;
}

void storage_kernel_context_enter(struct storage_io_context *saved)
{
    *saved = (struct storage_io_context){storage_io_async_context, storage_io_write_started};
    storage_io_async_context = false;
    storage_io_write_started = true;
}

void storage_kernel_context_leave(const struct storage_io_context *saved)
{
    storage_io_async_context = saved->asynchronous;
    storage_io_write_started = saved->write_started;
}

int storage_acquire_task_io(void)
{
    assert(execution_depth == 1 && storage_io_async_context);
    return admission_result;
}

int storage_select_node_volume(const struct storage_node *node, struct storage_volume **old)
{ (void)node; (void)old; abort(); }
void storage_restore_volume(struct storage_volume *old) { (void)old; abort(); }
int storage_inode_refresh(struct storage_node *node) { (void)node; abort(); }
void storage_begin_mutation(void) { abort(); }
void syscall_mm_writeprotect_file(uint32_t volume, const struct storage_node *node,
                                 uint64_t start, uint64_t end)
{ (void)volume; (void)node; (void)start; (void)end; abort(); }
int page_cache_writeback(uint32_t volume, const struct storage_node *node,
                         uint64_t start, uint64_t end, uint32_t budget,
                         const struct page_cache_writeback_ops *ops, void *context)
{
    assert(!storage_io_async_context && context && ops && budget);
    (void)volume; (void)node; (void)start; (void)end;
    return 0;
}

void device_del(struct device *device) { assert(device); }
void blk_drop_partitions(struct gendisk *disk) { assert(disk); }
void blk_mq_exit_hctxs(struct request_queue *queue) { assert(queue); }
void disk_release(struct gendisk *disk)
{
    assert(disk == &ide_disk.disk || disk == &fault_disk.disk);
    assert(disk_storage(disk->part0)->references == 0);
}

void complete(struct completion *done) { ++done->done; }
void wait_for_completion(struct completion *done) { assert(done->done == 1); --done->done; }
void blk_mq_wait_for_io(struct bio *bio, struct completion *done)
{ assert(bio->completed); wait_for_completion(done); }
void blk_mq_submit_bio(struct bio *bio) { (void)bio; abort(); }

static void submit_flush(struct bio *bio)
{
    assert(bio_op(bio) == REQ_OP_FLUSH && !bio->bi_iter.bi_size);
    assert(execution_depth == 1 && transport_locked && !storage_io_async_context);
    int result;
    if (bio->bi_bdev == ide_disk.disk.part0) {
        result = ide_flush_cache(&ide);
    } else {
        assert(bio->bi_bdev == fault_disk.disk.part0);
        ++transport_calls;
        result = transport_result;
    }
    bio->bi_status = errno_to_blk_status(result);
    bio_endio(bio);
}

static void submit_io(struct bio *bio)
{
    if (bio_op(bio) == REQ_OP_FLUSH) {
        submit_flush(bio);
        return;
    }

    assert(bio->bi_bdev == fault_disk.disk.part0 && execution_depth == 1);
    assert(!storage_io_async_context && storage_io_write_started);
    assert(bio->bi_iter.bi_sector == 0 && bio->bi_iter.bi_size == sizeof(media));
    assert(bio->bi_vcnt == 1 && bvec_virt(bio->bi_io_vec) == bounce_buffer);
    if (bio_op(bio) == REQ_OP_WRITE)
        memcpy(media, bounce_buffer, sizeof(media));
    else {
        assert(bio_op(bio) == REQ_OP_READ);
        memcpy(bounce_buffer, media, sizeof(media));
    }
    bio->bi_status = errno_to_blk_status(transport_result);
    bio_endio(bio);
}

static void publish(struct disk_storage *storage, unsigned minor)
{
    static const struct block_device_operations ops = { .submit_bio = submit_io };
    dev_t device = MKDEV(8, minor);
    *storage = (struct disk_storage) {
        .info = { .device = new_encode_dev(device), .blocks = 8, .block_size = 512, .max_blocks = 8 },
        .disk = { .part0 = &storage->part0.bdev, .queue = &storage->queue, .fops = &ops },
        .queue = { .limits = { .logical_block_size = 512 } },
        .part0 = { .bdev = { .bd_dev = device, .bd_nr_sectors = 8,
                            .bd_disk = &storage->disk, .bd_queue = &storage->queue } },
        .references = 1,
    };
    assert(block_publish_disk(storage->disk.part0) == 0);
}

static void check_module_buffer(const struct block_device_ref *ref)
{
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    transport_result = 0;
    memset(module_buffer, 0x6d, sizeof(module_buffer));
    assert(block_device_write(ref, 0, 1, module_buffer) == 0);
    assert(memcmp(media, module_buffer, sizeof(media)) == 0);
    assert(storage_io_async_context && !storage_io_write_started && !bounce_buffer);

    memset(module_buffer, 0, sizeof(module_buffer));
    transport_result = -EIO;
    assert(block_device_read(ref, 0, 1, module_buffer) == -EIO);
    assert(module_buffer[0] == 0 && module_buffer[sizeof(module_buffer) - 1] == 0);
    assert(storage_io_async_context && !storage_io_write_started && !bounce_buffer);

    allocation_fails = true;
    assert(block_device_read(ref, 0, 1, module_buffer) == -ENOMEM);
    assert(storage_io_async_context && !storage_io_write_started && !bounce_buffer);
    allocation_fails = false;
    transport_result = 0;
    assert(block_device_read(ref, 0, 1, module_buffer) == 0);
    assert(memcmp(media, module_buffer, sizeof(media)) == 0);
    assert(storage_io_async_context && !storage_io_write_started && !bounce_buffer);
    kernel_execution_unlock_irqrestore(flags);
}

int main(void)
{
    publish(&ide_disk, 1);
    publish(&fault_disk, 2);
    storage_io_async_context = true;
    g_volumes[0] = (struct storage_volume){.ready = true, .kind = STORAGE_VOLUME_IDE};
    assert(!block_device_get(ide_disk.info.device, &g_volumes[0].device_ref));
    assert(storage_sync_volume(0) == 0 && commands == 1 && last_command == 0xe7);
    assert(!execution_depth && storage_io_async_context && !storage_io_write_started);
    port_status = 0x41;
    assert(storage_sync_volume(0) == -EIO && commands == 1 && storage_io_async_context);

    block_device_put(&g_volumes[0].device_ref);
    assert(!block_device_get(fault_disk.info.device, &g_volumes[0].device_ref));
    check_module_buffer(&g_volumes[0].device_ref);
    transport_result = -EIO;
    assert(storage_sync_volume(0) == -EIO && transport_calls == 1);
    assert(storage_sync_volume(1) == -ENODEV && storage_sync_volume(STORAGE_MAX_VOLUMES) == -ENODEV);
    g_volumes[1] = (struct storage_volume){.ready = true, .kind = STORAGE_VOLUME_NVME};
    assert(!block_device_get(fault_disk.info.device, &g_volumes[1].device_ref));

    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    admission_result = -EAGAIN;
    assert(storage_sync_volume(0) == -EAGAIN && transport_calls == 1);
    assert(blkdev_issue_flush(fault_disk.disk.part0) == -EAGAIN && transport_calls == 1);
    assert(execution_depth == 1 && storage_io_async_context && !storage_io_write_started);
    admission_result = 0;
    transport_result = -ETIMEDOUT;
    assert(storage_sync_all() == -ETIMEDOUT && transport_calls == 3);
    assert(blkdev_issue_flush(fault_disk.disk.part0) == -ETIMEDOUT && transport_calls == 4);
    assert(execution_depth == 1 && storage_io_async_context && !storage_io_write_started);
    kernel_execution_unlock_irqrestore(flags);

    const struct storage_filesystem_ops readonly_ops = { .flags = STORAGE_FS_READONLY };
    g_volumes[1].fs_ops = &readonly_ops;
    assert(storage_sync_volume(1) == 0 && transport_calls == 4);
    del_gendisk(&fault_disk.disk);
    assert(storage_sync_volume(0) == -ENODEV && storage_sync_volume(1) == 0);
    assert(transport_calls == 4 && storage_io_async_context && !execution_depth);
    block_device_put(&g_volumes[0].device_ref);
    block_device_put(&g_volumes[1].device_ref);
    del_gendisk(&ide_disk.disk);
    put_disk(&ide_disk.disk);
    put_disk(&fault_disk.disk);
    puts("PASS storage sync: module buffers, ATA flush, outer execution ownership, admission, transport errors and read-only removal");
}

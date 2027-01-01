/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/spinlock.h>
#include <linux/blk-mq.h>
#include <linux/completion.h>
#include "internal.h"
#include "../blk-mq.h"
#include <reliefnt/storage_context.h>
#include <reliefnt/devfs.h>
#include <reliefnt/module.h>
#include <reliefnt/heap.h>
#include <reliefnt/mm.h>
#include <reliefnt/export.h>
#include <linux/errno.h>
#include <reliefnt/time.h>
#include <reliefnt/sched.h>
#include <reliefnt/storage_cache.h>

struct block_io_request {
    struct block_io_request *next;
    uint64_t first, started;
    uint32_t count, pid;
    bool write;
};

static struct block_device *devices,*last_device;
static uint64_t last_serial;
static DEFINE_RAW_SPINLOCK(block_devices_lock);

/** @brief Check admission for this device under the registry lock. */
static bool device_active_locked(const struct block_device *device)
{
    const struct disk_storage *storage = disk_storage(device);
    return storage->active;
}

/** @brief Settle real in-flight wall time while holding the device metadata lock.
 * @param device Live core identity. @param now Current monotonic milliseconds.
 * No callbacks or allocation; pending EAGAIN requests remain in flight.
 */
static void statistics_settle(struct block_device *device, uint64_t now)
{
    uint64_t delta = now - disk_storage(device)->statistics_at;
    disk_storage(device)->statistics_at = now;
    if (disk_storage(device)->statistics.in_flight)
        disk_storage(device)->statistics.io_ms += delta;
    disk_storage(device)->statistics.weighted_ms += delta * disk_storage(device)->statistics.in_flight;
}

/** @brief Drop one registry/resource identity without entering transport code.
 * @param device Owned core reference; must remain valid until decrement.
 * IRQ-safe; final heap free occurs after the registry lock is released.
 */
static void device_put(struct block_device *device)
{
    uint64_t flags;raw_spin_lock_irqsave(&block_devices_lock, flags);
    bool last=!--disk_storage(device)->references;
    raw_spin_unlock_irqrestore(&block_devices_lock,flags);
    if (last) {
        while (disk_storage(device)->requests) {
            struct block_io_request *r = disk_storage(device)->requests;
            disk_storage(device)->requests = r->next;
            kernel_free(r);
        }
        disk_release(device->bd_disk);
    }
}

/** @brief Unlink an exact core identity while the caller holds the registry lock.
 * @param device Stable linked core entry. Forced removal may retain live users.
 * Caller later drops the linked reference outside the lock; no callback/I/O.
 */
static void device_unlink_locked(struct block_device *device)
{
    struct block_device **at=&devices,*previous=NULL;
    while(*at && *at!=device){previous=*at;at=&disk_storage(*at)->next;}
    if(*at)*at=disk_storage(device)->next;
    if(last_device==device)last_device=previous;
    disk_storage(device)->next=NULL;disk_storage(device)->linked=false;disk_storage(device)->active=false;
}

static void unpublish_disk(struct block_device *bdev)
{
    blk_drop_partitions(bdev->bd_disk);
    device_del(bdev_dev(bdev));
}

/** @brief Close the exact registration after module admission/users drain.
 * @param context Ledger-owned core reference, stable through final release.
 * @return Zero or -EBUSY retaining entry/code if external users remain. No hardware
 * or callback; repeated quiesce is safe even after descriptor re-registration.
 */
static int device_close(void *context)
{
    struct block_device *device=context;uint64_t flags;
    raw_spin_lock_irqsave(&block_devices_lock, flags);
    if(disk_storage(device)->users){raw_spin_unlock_irqrestore(&block_devices_lock,flags);return -EBUSY;}
    bool linked=disk_storage(device)->linked;
    if(linked)device_unlink_locked(device);
    raw_spin_unlock_irqrestore(&block_devices_lock,flags);
    if(linked) {
        unpublish_disk(device);
        blk_mq_exit_hctxs(device->bd_queue);
        device_put(device);
        devtmpfs_notify();
    }
    return 0;
}

/** @brief Release the module's core identity after all quiesce/callback work.
 * @param context One ledger-owned already-closed device reference.
 * No transport callback, module lock or physical-memory ownership transfer.
 */
static void device_release(void *context) {device_put(context);}

/** @brief Publish a gendisk after device registration succeeds. */
int block_publish_disk(struct block_device *device)
{
    struct module *owner = device->bd_disk->fops->owner;
    uint64_t flags;raw_spin_lock_irqsave(&block_devices_lock, flags);
    for(struct block_device *at=devices;at;at=disk_storage(at)->next)
        if(new_encode_dev(at->bd_dev)==new_encode_dev(device->bd_dev) ||
           (device->bd_disk->disk_name[0] && !__builtin_strncmp(device->bd_disk->disk_name,
                                                           at->bd_disk->disk_name, DISK_NAME_LEN))){
            raw_spin_unlock_irqrestore(&block_devices_lock,flags);return -EBUSY;
        }
    if(last_serial==UINT64_MAX){raw_spin_unlock_irqrestore(&block_devices_lock,flags);return -EOVERFLOW;}
    disk_storage(device)->publish_order = ++last_serial;
    disk_storage(device)->linked = true;
    ++disk_storage(device)->references;
    if(last_device)disk_storage(last_device)->next=device;else devices=device;last_device=device;
    if(owner)++disk_storage(device)->references;
    raw_spin_unlock_irqrestore(&block_devices_lock,flags);
    int result=owner ? module_add_resource(owner,device_close,device_release,device) : 0;
    if(result){device_put(device);(void)device_close(device);}
    else {
        raw_spin_lock_irqsave(&block_devices_lock, flags);
        if(!disk_storage(device)->linked || test_bit(GD_DEAD, &device->bd_disk->state))result=test_bit(GD_DEAD, &device->bd_disk->state) ? -ENODEV : -EBUSY;
        if(!result) {
            disk_storage(device)->active=true;
        }
        raw_spin_unlock_irqrestore(&block_devices_lock,flags);
        if(result)(void)device_close(device);
    }
    if(!result)devtmpfs_notify();
    return result;
}

/** @brief Release the caller's disk reference, allowing open files to outlive removal. */
void put_disk(struct gendisk *disk)
{
    if (disk) device_put(disk->part0);
}
EXPORT_SYMBOL(put_disk);

/** @brief Stop admitting I/O to a failed medium without waiting on the caller's request.
 * @param disk Live disk. Unlinking and draining are left to del_gendisk().
 */
void blk_mark_disk_dead(struct gendisk *disk)
{
    if (!disk || !disk->part0) return;
    struct block_device *bdev = disk->part0;
    unsigned long flags;
    raw_spin_lock_irqsave(&block_devices_lock, flags);
    bool changed = !test_bit(GD_DEAD, &bdev->bd_disk->state);
    disk_storage(bdev)->active = false;
    set_bit(GD_DEAD, &bdev->bd_disk->state);
    raw_spin_unlock_irqrestore(&block_devices_lock, flags);
    if (changed) devtmpfs_notify();
}
EXPORT_SYMBOL(blk_mark_disk_dead);

/** @brief Unpublish a disk and drain actual driver calls, retaining open file identities. */
void del_gendisk(struct gendisk *disk)
{
    if (!disk || !disk->part0) return;
    struct block_device *bdev = disk->part0;
    DECLARE_COMPLETION_ONSTACK(drained);
    uint64_t flags;
    raw_spin_lock_irqsave(&block_devices_lock, flags);
    bool linked = disk_storage(bdev)->linked;
    set_bit(GD_DEAD, &bdev->bd_disk->state);
    if (linked) device_unlink_locked(bdev);
    bool wait = disk_storage(bdev)->dispatching != 0;
    if (wait) disk_storage(bdev)->drain = &drained;
    raw_spin_unlock_irqrestore(&block_devices_lock, flags);
    if (wait) wait_for_completion(&drained);
    if (linked) {
        unpublish_disk(bdev);
        blk_mq_exit_hctxs(bdev->bd_queue);
        devtmpfs_notify();
        device_put(bdev);
    }
}
EXPORT_SYMBOL(del_gendisk);

/** @brief Pin a published identity and its LIVE code under registry exclusion.
 * @param device Stable candidate under block_devices_lock.
 * @param out Empty required external token output.
 * @return Zero, -ENODEV or -EOVERFLOW; registry-to-module lock order only.
 */
static int device_get_locked(struct block_device *device,struct block_device_ref *out)
{
    if(!device_active_locked(device))return -ENODEV;
    if(disk_storage(device)->references==UINT64_MAX || disk_storage(device)->users == INT32_MAX)return -EOVERFLOW;
    if(!try_module_get(device->bd_disk->fops->owner))return -ENODEV;
    ++disk_storage(device)->references;++disk_storage(device)->users;*out=(struct block_device_ref){.device=device};return 0;
}

/** @brief Pin this exact open disk for deferred I/O, even if its dev_t is reused. */
int block_device_retain(struct block_device *device, struct block_device_ref *out)
{
    if (!device || !out || out->device) return -EINVAL;
    uint64_t flags;
    raw_spin_lock_irqsave(&block_devices_lock, flags);
    int rc = device_get_locked(device, out);
    raw_spin_unlock_irqrestore(&block_devices_lock, flags);
    return rc;
}

/** @brief Resolve dev_t without callbacks and retain its complete code identity.
 * @param device Nonzero native device number.
 * @param out Required empty external token, unchanged on error.
 * @return Zero or -EINVAL/-EBUSY/-ENODEV/-EOVERFLOW. IRQ-safe, no allocation/I/O.
 */
int block_device_get(uint64_t device,struct block_device_ref *out)
{
    if(!out || !device)return -EINVAL;if(out->device)return -EBUSY;
    int result=-ENODEV;uint64_t flags;raw_spin_lock_irqsave(&block_devices_lock, flags);
    for(struct block_device *at=devices;at;at=disk_storage(at)->next)
        if(new_encode_dev(at->bd_dev)==device){result=device_get_locked(at,out);break;}
    raw_spin_unlock_irqrestore(&block_devices_lock,flags);return result;
}

/** @brief Enumerate live registrations using a monotonic nonreused serial cursor.
 * @param cursor Required in/out serial, zero starts; changes only on success.
 * @param out Empty required external token, caller later consumes with put.
 * @return Zero, -ENOENT or -EINVAL/-EBUSY/-EOVERFLOW; IRQ-safe, no callbacks/I/O.
 */
int block_device_next(uint64_t *cursor,struct block_device_ref *out)
{
    if(!cursor || !out)return -EINVAL;if(out->device)return -EBUSY;
    int result=-ENOENT;uint64_t flags;raw_spin_lock_irqsave(&block_devices_lock, flags);
    for(struct block_device *at=devices;at;at=disk_storage(at)->next) {
        if(disk_storage(at)->publish_order<=*cursor)continue;
        int found=device_get_locked(at,out);
        if(found==-ENODEV)continue;
        result=found;if(!found)*cursor=disk_storage(at)->publish_order;break;
    }
    raw_spin_unlock_irqrestore(&block_devices_lock,flags);return result;
}

/** @brief Consume an external block/code reference without entering driver code.
 * @param reference Owned noncopyable token, NULL/empty accepted and cleared first.
 * IRQ-safe; entry heap and module count release happen outside the registry lock.
 */
void block_device_put(struct block_device_ref *reference)
{
    if(!reference || !reference->device)return;
    struct block_device *device=reference->device;
    *reference=(struct block_device_ref){0};
    struct module *owner=device->bd_disk->fops->owner;
    uint64_t flags;raw_spin_lock_irqsave(&block_devices_lock, flags);--disk_storage(device)->users;
    raw_spin_unlock_irqrestore(&block_devices_lock,flags);
    device_put(device);module_put(owner);
}

/** @brief Copy block geometry and current read-only policy through a held token.
 * @param reference Borrowed stable nonempty token.
 * @param out Required writable scalar snapshot, no reference transferred.
 * @return Zero or -EINVAL; no lock, allocation, I/O or provider callback.
 */
int block_device_info(const struct block_device_ref *reference,struct block_device_info *out)
{
    if(!reference || !reference->device || !out)return -EINVAL;
    *out=disk_storage(reference->device)->info;
    out->blocks = bdev_nr_sectors(reference->device) / (out->block_size >> SECTOR_SHIFT);
    if (bdev_read_only(reference->device) || reference->device->bd_writers < 0)
        out->flags |= BLOCK_DEVICE_READ_ONLY;
    return 0;
}

/** @brief Return the registration identity retained by an open device token.
 * @param reference Borrowed token whose caller retains the device lifetime.
 * @return Nonzero immutable registration serial, or zero for an empty token.
 * Disconnection preserves this identity. No callbacks, locks or allocation.
 */
uint64_t block_device_sequence(const struct block_device_ref *reference)
{
    return reference && reference->device ? reference->device->bd_disk->diskseq : 0;
}
EXPORT_SYMBOL(block_device_sequence);

uint64_t block_device_lookup_generation(const struct block_device_ref *reference)
{
    if(!reference || !reference->device)return 0;
    uint64_t flags;raw_spin_lock_irqsave(&block_devices_lock, flags);
    uint64_t generation=device_active_locked(reference->device) ? disk_storage(reference->device)->lookup_generation : 0;
    raw_spin_unlock_irqrestore(&block_devices_lock,flags);return generation;
}
EXPORT_SYMBOL(block_device_lookup_generation);

/** @brief Wake the owner of a synchronous stack bio after the last transfer. */
static void io_complete(struct bio *bio)
{
    complete(bio->bi_private);
}

static int submit_transport_bio(struct block_device *bdev, enum req_op op, uint64_t first,
                                uint32_t count, void *data)
{
    struct bio bio;
    struct bio_vec vec;
    unsigned int size = bdev_logical_block_size(bdev);
    struct page page = { .virtual = (void *)((uintptr_t)data & PAGE_MASK) };
    bio_init(&bio, bdev, &vec, 1, op);
    bio.bi_iter.bi_sector = first * (size >> SECTOR_SHIFT);
    if (count && !bio_add_page(&bio, &page, count * size, (uintptr_t)data & (PAGE_SIZE - 1)))
        return -EINVAL;
    uint64_t flags;
    raw_spin_lock_irqsave(&block_devices_lock, flags);
    if (!device_active_locked(bdev)) {
        raw_spin_unlock_irqrestore(&block_devices_lock, flags);
        return -ENODEV;
    }
    ++disk_storage(bdev)->dispatching;
    raw_spin_unlock_irqrestore(&block_devices_lock, flags);
    DECLARE_COMPLETION_ONSTACK(done);
    bio.bi_end_io = io_complete;
    bio.bi_private = &done;
    if (bdev->bd_disk->fops->submit_bio)
        bdev->bd_disk->fops->submit_bio(&bio);
    else
        blk_mq_submit_bio(&bio);
    blk_mq_wait_for_io(&bio, &done);
    struct completion *drain = NULL;
    raw_spin_lock_irqsave(&block_devices_lock, flags);
    if (!--disk_storage(bdev)->dispatching) {
        drain = disk_storage(bdev)->drain;
        disk_storage(bdev)->drain = NULL;
    }
    raw_spin_unlock_irqrestore(&block_devices_lock, flags);
    if (drain) complete(drain);
    return blk_status_to_errno(bio.bi_status);
}

/** @brief Transfer a CPU buffer through a bio with direct-mapped backing.
 * @param bdev Held block device. @param first First logical block.
 * @param count Number of logical blocks. @param data Borrowed kernel buffer.
 * @param write True to copy the source to the device.
 * @return Zero on completion or a negative errno, including retryable I/O.
 */
static int transfer_buffer(struct block_device *bdev, uint64_t first,
                           uint32_t count, void *data, bool write)
{
    enum req_op op = write ? REQ_OP_WRITE : REQ_OP_READ;
    uint64_t length = (uint64_t)count * bdev_logical_block_size(bdev);
    if (length > INT32_MAX)
        return -EINVAL;
    if (mm_virt_to_phys(data))
        return submit_transport_bio(bdev, op, first, count, data);

    /* Native filesystem modules can pass their privately mapped data pages.
     * Use stable direct-map backing for this command and prevent a driver
     * from retaining its address as the identity of a replayable read. */
    void *buffer = kernel_malloc(length);
    if (!buffer)
        return -ENOMEM;
    if (write)
        __builtin_memcpy(buffer, data, length);
    struct storage_io_context saved;
    storage_kernel_context_enter(&saved);
    int result = submit_transport_bio(bdev, op, first, count, buffer);
    storage_kernel_context_leave(&saved);
    if (!result && !write)
        __builtin_memcpy(data, buffer, length);
    kernel_free(buffer);
    return result;
}

/** @brief Dispatch a complete extent with external and executing code ownership.
 * @param reference Borrowed stable nonempty token, kept through the callback.
 * @param first First logical block. @param count Nonzero bounded block count.
 * @param buffer Stable kernel count*block_size bytes, readable/writable by direction.
 * @param write True for write, false for read. @param native_write True
 * when the selected filesystem owns cache updates for this write.
 * @return Zero or argument/readonly/admission/native errno, -EAGAIN unchanged.
 * Task context under caller/driver exclusion, never a registry lock over I/O.
 */
static int device_transfer(const struct block_device_ref *reference,uint64_t first,
                            uint32_t count,void *buffer,bool write,bool native_write)
{
    if(!reference || !reference->device || !buffer)return -EINVAL;
    uint64_t flags;raw_spin_lock_irqsave(&block_devices_lock, flags);
    bool active=device_active_locked(reference->device);
    raw_spin_unlock_irqrestore(&block_devices_lock,flags);
    if(!active)return -ENODEV;
    struct module *owner = reference->device->bd_disk->fops->owner;
    const struct block_device_info *info = &disk_storage(reference->device)->info;
    uint64_t blocks = bdev_nr_sectors(reference->device) / (info->block_size >> SECTOR_SHIFT);
    if(!count || count>info->max_blocks || first>=blocks || count>blocks-first ||
       (uint64_t)count*info->block_size>SIZE_MAX)return -EINVAL;
    if (write && bdev_read_only(reference->device)) return -EROFS;
    if(!module_execution_get(owner))return -ENODEV;
    struct block_device *device = reference->device;
    uint32_t pid = sched_current_pid();
    uint64_t now = time_uptime_ms();
    struct block_io_request local = {
        .first = first, .count = count, .pid = pid, .write = write, .started = now};
    raw_spin_lock_irqsave(&block_devices_lock, flags);
    int admission = !device_active_locked(device) ? -ENODEV :
        write && (bdev_read_only(device) || device->bd_writers < 0) ? -EROFS : 0;
    if (admission) {
        raw_spin_unlock_irqrestore(&block_devices_lock, flags);
        module_execution_put(owner);
        return admission;
    }
    /* Advance before transport entry, including partial/error/retry writes.
     * Direct .ko users of block_device_write cannot bypass name invalidation. */
    if(write && !++disk_storage(device)->lookup_generation)++disk_storage(device)->lookup_generation;
    struct block_io_request *request = disk_storage(device)->requests;
    while (request && (request->pid != pid || request->first != first || request->count != count ||
                       request->write != write))
        request = request->next;
    bool retained = request != NULL;
    if (!request) {
        request = &local;
        statistics_settle(device, now);
        ++disk_storage(device)->statistics.in_flight;
        request->next = disk_storage(device)->requests;
        disk_storage(device)->requests = request;
    }
    raw_spin_unlock_irqrestore(&block_devices_lock, flags);
    if(write) {
        uint64_t ratio=info->block_size/512u;
        /* Native filesystems address media in 512-byte sectors. Writes beyond
         * that representable space cannot overlap one of their cache keys. */
        if(first<=UINT64_MAX/ratio) {
            uint64_t sector=first*ratio,remaining=(uint64_t)count*ratio;
            while(remaining) {
                uint32_t chunk=remaining>UINT32_MAX ? UINT32_MAX : (uint32_t)remaining;
                if(chunk>UINT64_MAX-sector)chunk=(uint32_t)(UINT64_MAX-sector);
                if(!chunk)break;
                storage_filesystem_cache_event_device(device, sector, chunk, !native_write);
                remaining-=chunk;sector+=chunk;
            }
        }
    }
    int result = transfer_buffer(device, first, count, buffer, write);
    if (result == -EAGAIN && !retained) {
        /* Synchronous I/O needs no accounting allocation. Preserve asynchronous
         * timing when possible; telemetry OOM must not change transport results. */
        struct block_io_request *pending = kernel_malloc(sizeof(*pending));
        if (pending)
            *pending = local;
        now = time_uptime_ms();
        raw_spin_lock_irqsave(&block_devices_lock, flags);
        statistics_settle(device, now);
        struct block_io_request **link = &disk_storage(device)->requests;
        while (*link && *link != request)
            link = &(*link)->next;
        if (pending) {
            pending->next = request->next;
            *link = pending;
        } else {
            *link = request->next;
            --disk_storage(device)->statistics.in_flight;
        }
        raw_spin_unlock_irqrestore(&block_devices_lock, flags);
    } else if (result != -EAGAIN) {
        now = time_uptime_ms();
        raw_spin_lock_irqsave(&block_devices_lock, flags);
        statistics_settle(device, now);
        --disk_storage(device)->statistics.in_flight;
        struct block_io_request **link = &disk_storage(device)->requests;
        while (*link && *link != request)
            link = &(*link)->next;
        if (*link)
            *link = request->next;
        if (!result) {
            struct block_io_stats *st = &disk_storage(device)->statistics;
            uint64_t elapsed = now - request->started;
            if (write) {
                ++st->writes;
                st->write_sectors += (uint64_t)count * (info->block_size / 512);
                st->write_ms += elapsed;
            } else {
                ++st->reads;
                st->read_sectors += (uint64_t)count * (info->block_size / 512);
                st->read_ms += elapsed;
            }
        }
        raw_spin_unlock_irqrestore(&block_devices_lock, flags);
        if (retained)
            kernel_free(request);
        if (!result) {
            struct task_struct *task = sched_current_task();
            if (task) {
                if (write)
                    task->proc_write_bytes += (uint64_t)count * info->block_size;
                else
                    task->proc_read_bytes += (uint64_t)count * info->block_size;
            }
        }
    }
    module_execution_put(owner);return result;
}

/** @brief Read one complete bounded extent through the referenced transport.
 * @param reference Borrowed owned token. @param first First logical block.
 * @param count Nonzero bounded blocks. @param buffer Writable count*block_size bytes.
 * @return Zero or validation/admission/native errno. Task context, no registry I/O lock.
 */
int block_device_read(const struct block_device_ref *reference,uint64_t first,uint32_t count,void *buffer)
{return device_transfer(reference,first,count,buffer,false,false);}

/** @brief Write one complete bounded extent through the referenced transport.
 * @param reference Borrowed owned token. @param first First logical block.
 * @param count Nonzero bounded blocks. @param buffer Readable count*block_size bytes.
 * @return Zero or validation/readonly/admission/native errno. No registry I/O lock.
 */
int block_device_write(const struct block_device_ref *reference,uint64_t first,uint32_t count,const void *buffer)
{return device_transfer(reference,first,count,(void *)buffer,true,false);}

int block_device_write_native(const struct block_device_ref *reference,uint64_t first,
                              uint32_t count,const void *buffer)
{return device_transfer(reference,first,count,(void *)buffer,true,true);}

/** @brief Flush only a referenced actual provider, preserving its native error.
 * @param reference Borrowed owned token, stable until callback return.
 * @return Zero, -EINVAL/-ENODEV or native errno; no callback is needed only for
 * explicitly read-only/write-through devices. Task context, no registry I/O lock.
 */
int block_device_flush(const struct block_device_ref *reference)
{
    if(!reference || !reference->device)return -EINVAL;
    uint64_t flags;raw_spin_lock_irqsave(&block_devices_lock, flags);
    bool active=device_active_locked(reference->device);
    raw_spin_unlock_irqrestore(&block_devices_lock,flags);
    if(!active)return -ENODEV;
    struct module *owner = reference->device->bd_disk->fops->owner;
    if (!module_execution_get(owner)) return -ENODEV;
    int result = submit_transport_bio(reference->device, REQ_OP_FLUSH, 0, 0, NULL);
    module_execution_put(owner);return result;
}

EXPORT_SYMBOL(block_device_get);
EXPORT_SYMBOL(block_device_next);
EXPORT_SYMBOL(block_device_put);
EXPORT_SYMBOL(block_device_info);
EXPORT_SYMBOL(block_device_read);
EXPORT_SYMBOL(block_device_write);
EXPORT_SYMBOL(block_device_flush);

/** @brief Visit admitted transports with exact identity/execution pins to cancel I/O.
 * @param pid Exiting task identity, zero ignored.
 * Caller supplies storage/execution exclusion; no registry lock spans a callback.
 * Enumeration uses monotonic serials and each token is consumed after execution.
 */
void block_device_cancel_all(uint32_t pid)
{
    if(!pid)return;
    uint64_t cursor=0;struct block_device_ref ref={0};
    while(!block_device_next(&cursor,&ref)) {
        struct gendisk *disk = ref.device->bd_disk;
        const struct block_transport_operations *ops = disk_storage(ref.device)->operations;
        if (ops && ops->cancel && module_execution_get(disk->fops->owner)) {
            ops->cancel(disk->private_data, pid);
            module_execution_put(disk->fops->owner);
        }
        for (;;) {
            uint64_t flags;
            raw_spin_lock_irqsave(&block_devices_lock, flags);
            struct block_device *device = ref.device;
            struct block_io_request **link = &disk_storage(device)->requests;
            while (*link && (*link)->pid != pid)
                link = &(*link)->next;
            struct block_io_request *request = *link;
            if (request) {
                statistics_settle(device, time_uptime_ms());
                --disk_storage(device)->statistics.in_flight;
                *link = request->next;
            }
            raw_spin_unlock_irqrestore(&block_devices_lock, flags);
            if (!request)
                break;
            kernel_free(request);
        }
        block_device_put(&ref);
    }
}
EXPORT_SYMBOL(block_device_cancel_all);

/** @brief Read successful complete-transfer counters from a retained registration.
 * @param ref Required live reference. @param out Required output.
 * @return Zero or EINVAL, IRQ-safe metadata lock and no provider callbacks.
 */
int block_device_statistics(const struct block_device_ref *ref, struct block_io_stats *out)
{
    if (!ref || !ref->device || !out)
        return -EINVAL;
    uint64_t flags;
    raw_spin_lock_irqsave(&block_devices_lock, flags);
    statistics_settle(ref->device, time_uptime_ms());
    *out = disk_storage(ref->device)->statistics;
    raw_spin_unlock_irqrestore(&block_devices_lock, flags);
    return 0;
}

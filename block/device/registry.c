/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/block_map.h>
#include <linux/blk-mq.h>
#include <linux/completion.h>
#include "internal.h"
#include <reliefnt/storage_context.h>
#include <reliefnt/devfs.h>
#include <reliefnt/module.h>
#include <reliefnt/heap.h>
#include <reliefnt/lock.h>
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
static struct kernel_spinlock device_lock=KERNEL_SPINLOCK_INIT;

static uint32_t disk_numbers,optical_numbers;

/** @brief Check the device and any backing disk under the registry lock. */
static bool device_active_locked(const struct block_device *device)
{
    return device->active && (!device->backing || device->backing->active);
}

/** @brief Settle real in-flight wall time while holding the device metadata lock.
 * @param device Live core identity. @param now Current monotonic milliseconds.
 * No callbacks or allocation; pending EAGAIN requests remain in flight.
 */
static void statistics_settle(struct block_device *device, uint64_t now)
{
    uint64_t delta = now - device->statistics_at;
    device->statistics_at = now;
    if (device->statistics.in_flight)
        device->statistics.io_ms += delta;
    device->statistics.weighted_ms += delta * device->statistics.in_flight;
}

/** @brief Reserve stable Linux identities independently of registry admission.
 * @param optical Select standard optical major 11 or dynamic block major 259.
 * @return Unique dev_t or zero on namespace exhaustion. IRQ-safe; failed probes
 * consume gaps, no callbacks/allocations and no registration/module self-pin.
 */
uint64_t block_device_allocate_number(bool optical)
{
    uint64_t flags;kernel_spin_lock_irqsave(&device_lock,&flags);
    uint32_t *next=optical ? &optical_numbers : &disk_numbers;
    uint32_t limit=optical ? 32768u : 4096u;
    uint64_t number=*next<limit ? block_device_make_number(optical ? 11u : 259u,(*next)++*(optical ? 1u : 256u)) : 0;
    kernel_spin_unlock_irqrestore(&device_lock,flags);return number;
}

/** @brief Drop one registry/resource identity without entering transport code.
 * @param device Owned core reference; must remain valid until decrement.
 * IRQ-safe; final heap free occurs after the registry lock is released.
 */
static void device_put(struct block_device *device)
{
    uint64_t flags;kernel_spin_lock_irqsave(&device_lock,&flags);
    bool last=!--device->references;
    kernel_spin_unlock_irqrestore(&device_lock,flags);
    if (last) {
        struct block_device *backing = device->backing;
        while (device->requests) {
            struct block_io_request *r = device->requests;
            device->requests = r->next;
            kernel_free(r);
        }
        if (device->release_disk) device->release_disk(&device->disk);
        if (device->allocation) kernel_free(device->allocation);
        kernel_free(device);
        if (backing) device_put(backing);
    }
}

/** @brief Unlink an exact core identity while the caller holds the registry lock.
 * @param device Stable linked core entry. Forced removal may retain live users.
 * Caller later drops the linked reference outside the lock; no callback/I/O.
 */
static void device_unlink_locked(struct block_device *device)
{
    struct block_device **at=&devices,*previous=NULL;
    while(*at && *at!=device){previous=*at;at=&(*at)->next;}
    if(*at)*at=device->next;
    if(last_device==device)last_device=previous;
    device->next=NULL;device->linked=false;device->active=false;
    if (device->backing)
        __atomic_store_n(&device->backing->mapped, NULL, __ATOMIC_RELAXED);
}

/** @brief Unlink a dependent view before releasing the backing disk. */
static struct block_device *device_revoke_map_locked(struct block_device *source)
{
    struct block_device *view = source->mapped;
    if (view) device_unlink_locked(view);
    return view;
}

/** @brief Close the exact registration after module admission/users drain.
 * @param context Ledger-owned core reference, stable through final release.
 * @return Zero or -EBUSY retaining entry/code if external users remain. No hardware
 * or callback; repeated quiesce is safe even after descriptor re-registration.
 */
static int device_close(void *context)
{
    struct block_device *device=context;uint64_t flags;
    kernel_spin_lock_irqsave(&device_lock,&flags);
    if(device->users){kernel_spin_unlock_irqrestore(&device_lock,flags);return -EBUSY;}
    bool linked=device->linked;
    struct block_device *view = device_revoke_map_locked(device);
    if(linked)device_unlink_locked(device);
    kernel_spin_unlock_irqrestore(&device_lock,flags);
    if (view) device_put(view);
    if(linked) {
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

/** @brief Validate actual advertised geometry and complete required operations.
 * @param registration Borrowed persistent descriptor, NULL rejected.
 * @return True only for nonzero identity/extent, supported flags and operations;
 * no arbitrary disk count/capacity limit, allocation, provider call or lock.
 */
static bool device_valid(const struct block_device_registration *registration)
{
    if (!registration || (!registration->operations && !registration->fops)) return false;
    const struct block_device_info *info=&registration->info;
    const struct block_transport_operations *ops=registration->operations;
    if(!info->device || !info->blocks || !info->max_blocks || info->block_size<512 ||
       (info->block_size&(info->block_size-1u)) ||
       (info->flags&~(BLOCK_DEVICE_READ_ONLY|BLOCK_DEVICE_REMOVABLE|BLOCK_DEVICE_OPTICAL|BLOCK_DEVICE_WRITE_THROUGH|BLOCK_DEVICE_SWAP_SAFE)))return false;
    uint32_t ratio = info->block_size / SECTOR_SIZE;
    if (info->device > UINT32_MAX || info->blocks > UINT64_MAX / ratio)
        return false;
    if (registration->fops)
        return registration->fops->owner == registration->owner &&
               (registration->mq_ops ? registration->mq_ops->queue_rq != NULL :
                                       registration->fops->submit_bio != NULL) &&
               info->max_blocks <= INT32_MAX / info->block_size;
    return ops->read && ((info->flags&BLOCK_DEVICE_READ_ONLY) || ops->write) &&
        ((info->flags&(BLOCK_DEVICE_READ_ONLY|BLOCK_DEVICE_WRITE_THROUGH)) || ops->flush);
}

/** @brief Enable a read-only view of a still-live, unchanged backing disk.
 * Caller holds the registry lock. The source reference keeps the identity valid
 * during admission. Retain the core identity without pinning transport code.
 */
static int bind_map_locked(struct block_device *device, struct block_device *source,
                           uint64_t generation)
{
    if (!source->active) return -ENODEV;
    if (source->lookup_generation != generation) return -EAGAIN;
    if (source->mapped) return -EBUSY;
    if (source->references == UINT64_MAX) return -EOVERFLOW;
    for (const struct block_io_request *at = source->requests; at; at = at->next)
        if (at->write) return -EBUSY;
    ++source->references;
    device->backing = source;
    __atomic_store_n(&source->mapped, device, __ATOMIC_RELAXED);
    return 0;
}

/** @brief Reserve a dev_t and publish it after establishing lifetime ownership.
 * @param registration Persistent immutable descriptor and driver-owned context.
 * @param source Optional pinned backing disk for a built-in read-only view.
 * @param generation Backing disk's verified write generation, or zero.
 * @param allocation Optional memory to retire with the registered device.
 * @return Zero or a negative errno. No allocation or callback under device_lock.
 */
static int register_transport(const struct block_device_registration *registration,
                           struct block_device *source, uint64_t generation, void *allocation)
{
    if(!device_valid(registration))return -EINVAL;
    struct block_device *device=kernel_malloc(sizeof(*device));if(!device)return -ENOMEM;
    const struct block_device_info *info = &registration->info;
    uint32_t ratio = info->block_size / SECTOR_SIZE;
    uint64_t limit = (uint64_t)info->max_blocks * ratio;
    uint32_t max_sectors = limit > UINT32_MAX ? UINT32_MAX : (uint32_t)limit;
    uint32_t devt = new_decode_dev(info->device);
    *device = (struct block_device){
        .registration = registration, .references = 1, .lookup_generation = 1,
        .bd_dev = devt, .bd_disk = &device->disk, .bd_queue = &device->queue,
        .bd_nr_sectors = info->blocks * ratio,
        .disk = {
            .major = MAJOR(devt), .first_minor = MINOR(devt), .minors = 1,
            .queue = &device->queue, .part0 = device, .private_data = registration->context,
            .fops = registration->fops,
        },
        .queue = {
            .disk = &device->disk, .queuedata = registration->context,
            .mq_ops = registration->mq_ops,
            .limits = { .logical_block_size = info->block_size, .physical_block_size = info->block_size,
                        .io_min = info->block_size,
                        .max_sectors = max_sectors, .max_hw_sectors = max_sectors },
        },
    };
    int result = block_publish_disk(device, source, generation, allocation);
    device_put(device);
    return result;
}

int block_publish_disk(struct block_device *device, struct block_device *source,
                       uint64_t generation, void *allocation)
{
    const struct block_device_registration *registration = device->registration;
    if (!device_valid(registration)) return -EINVAL;
    uint64_t flags;kernel_spin_lock_irqsave(&device_lock,&flags);
    for(struct block_device *at=devices;at;at=at->next)
        if(at->registration->info.device==registration->info.device ||
           (device->disk.disk_name[0] && !__builtin_strncmp(device->disk.disk_name,
                                                           at->disk.disk_name, DISK_NAME_LEN))){
            kernel_spin_unlock_irqrestore(&device_lock,flags);return -EBUSY;
        }
    if(last_serial==UINT64_MAX){kernel_spin_unlock_irqrestore(&device_lock,flags);return -EOVERFLOW;}
    device->serial = device->disk.diskseq = ++last_serial;
    device->linked = true;
    ++device->references;
    if(last_device)last_device->next=device;else devices=device;last_device=device;
    if(registration->owner)++device->references;
    kernel_spin_unlock_irqrestore(&device_lock,flags);
    int result=registration->owner ? module_add_resource(registration->owner,device_close,device_release,device) : 0;
    if(result){device_put(device);(void)device_close(device);}
    else {
        kernel_spin_lock_irqsave(&device_lock,&flags);
        if(!device->linked || device->revoked)result=device->revoked ? -ENODEV : -EBUSY;
        else if(source)result=bind_map_locked(device,source,generation);
        if(!result) {
            device->allocation=allocation;
            device->active=true;
        }
        kernel_spin_unlock_irqrestore(&device_lock,flags);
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

/** @brief Unpublish a disk and drain actual driver calls, retaining open file identities. */
void del_gendisk(struct gendisk *disk)
{
    if (!disk || !disk->part0) return;
    struct block_device *bdev = disk->part0;
    DECLARE_COMPLETION_ONSTACK(drained);
    uint64_t flags;
    kernel_spin_lock_irqsave(&device_lock, &flags);
    bool linked = bdev->linked;
    bdev->revoked = true;
    struct block_device *view = device_revoke_map_locked(bdev);
    if (linked) device_unlink_locked(bdev);
    bool wait = bdev->dispatching != 0;
    if (wait) bdev->drain = &drained;
    kernel_spin_unlock_irqrestore(&device_lock, flags);
    if (wait) wait_for_completion(&drained);
    if (view) device_put(view);
    if (linked) {
        devtmpfs_notify();
        device_put(bdev);
    }
}
EXPORT_SYMBOL(del_gendisk);

/** @brief Publish an independent block transport. */
int register_block_device(const struct block_device_registration *registration)
{
    return register_transport(registration, NULL, 0, NULL);
}

int register_block_readonly_map(const struct block_device_registration *registration,
                                const struct block_device_ref *source, uint64_t generation,
                                void *allocation)
{
    const uint32_t flags = BLOCK_DEVICE_READ_ONLY;
    if (!registration || registration->owner || (registration->info.flags & flags) != flags ||
        !source || !source->device || !generation ||
        (source->device->registration->info.flags & BLOCK_DEVICE_OPTICAL))
        return -EINVAL;
    return register_transport(registration, source->device, generation, allocation);
}

/** @brief Observe the references used for deferred removal. */
int block_map_open_count(uint64_t number)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&device_lock, &flags);
    int result = -ENODEV;
    for (struct block_device *device = devices; device; device = device->next) {
        if (device->registration->info.device == number && device->backing) {
            result = device->users > INT32_MAX ? INT32_MAX : (int)device->users;
            break;
        }
    }
    kernel_spin_unlock_irqrestore(&device_lock, flags);
    return result;
}

/** @brief Remove an idle map or retire it when its final open reference drops. */
int block_map_remove(uint64_t number, bool deferred)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&device_lock, &flags);
    struct block_device *device = devices;
    while (device && (device->registration->info.device != number || !device->backing))
        device = device->next;
    int result = -ENODEV;
    struct block_device *retired = NULL;
    if (device) {
        if (!device->users) {
            device_unlink_locked(device);
            retired = device;
            result = 0;
        } else if (deferred) {
            device->autoclear = true;
            result = 0;
        } else {
            result = -EBUSY;
        }
    }
    kernel_spin_unlock_irqrestore(&device_lock, flags);
    if (retired) {
        device_put(retired);
        devtmpfs_notify();
    }
    return result;
}

/** @brief Unpublish only an idle descriptor, preserving active open/mount users.
 * @param registration Stable exact descriptor, NULL rejected.
 * @return Zero, -EINVAL/-ENOENT/-EBUSY. No hardware STOP or provider callback;
 * the caller retains responsibility for its context and controller backing.
 */
int unregister_block_device(const struct block_device_registration *registration)
{
    if(!registration)return -EINVAL;
    uint64_t flags;kernel_spin_lock_irqsave(&device_lock,&flags);
    struct block_device *device=devices;
    while(device && device->registration!=registration)device=device->next;
    if(!device){kernel_spin_unlock_irqrestore(&device_lock,flags);return -ENOENT;}
    if(device->users){kernel_spin_unlock_irqrestore(&device_lock,flags);return -EBUSY;}
    struct block_device *view = device_revoke_map_locked(device);
    device_unlink_locked(device);kernel_spin_unlock_irqrestore(&device_lock,flags);
    if (view) device_put(view);
    device_put(device);
    devtmpfs_notify();
    return 0;
}

/** @brief Close I/O admission for a physically removed exact block registration.
 * @param registration Stable provider descriptor retained until idle unregister.
 * @return Zero or EINVAL/ENOENT. Task context; existing references retain their
 * original metadata/code, but cannot invoke new transport I/O. No callback or
 * allocation occurs under the lock, and removal never reuses the device number.
 */
int disconnect_block_device(const struct block_device_registration *registration)
{
    if(!registration)return -EINVAL;
    uint64_t flags;kernel_spin_lock_irqsave(&device_lock,&flags);
    struct block_device *device=devices;
    while(device && device->registration!=registration)device=device->next;
    struct block_device *view = NULL;
    if(device){
        device->active=false;device->revoked=true;
        view = device_revoke_map_locked(device);
    }
    kernel_spin_unlock_irqrestore(&device_lock,flags);
    if (view) device_put(view);
    if(device)devtmpfs_notify();
    return device ? 0 : -ENOENT;
}
EXPORT_SYMBOL(disconnect_block_device);

/** @brief Pin a published identity and its LIVE code under registry exclusion.
 * @param device Stable candidate under device_lock.
 * @param out Empty required external token output.
 * @return Zero, -ENODEV or -EOVERFLOW; registry-to-module lock order only.
 */
static int device_get_locked(struct block_device *device,struct block_device_ref *out)
{
    if(!device_active_locked(device))return -ENODEV;
    if(device->references==UINT64_MAX || device->users==UINT64_MAX)return -EOVERFLOW;
    if(!try_module_get(device->registration->owner))return -ENODEV;
    ++device->references;++device->users;*out=(struct block_device_ref){.device=device};return 0;
}

/** @brief Pin this exact open disk for deferred I/O, even if its dev_t is reused. */
int block_device_retain(struct block_device *device, struct block_device_ref *out)
{
    if (!device || !out || out->device) return -EINVAL;
    uint64_t flags;
    kernel_spin_lock_irqsave(&device_lock, &flags);
    int rc = device_get_locked(device, out);
    kernel_spin_unlock_irqrestore(&device_lock, flags);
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
    int result=-ENODEV;uint64_t flags;kernel_spin_lock_irqsave(&device_lock,&flags);
    for(struct block_device *at=devices;at;at=at->next)
        if(at->registration->info.device==device){result=device_get_locked(at,out);break;}
    kernel_spin_unlock_irqrestore(&device_lock,flags);return result;
}

/** @brief Enumerate live registrations using a monotonic nonreused serial cursor.
 * @param cursor Required in/out serial, zero starts; changes only on success.
 * @param out Empty required external token, caller later consumes with put.
 * @return Zero, -ENOENT or -EINVAL/-EBUSY/-EOVERFLOW; IRQ-safe, no callbacks/I/O.
 */
int block_device_next(uint64_t *cursor,struct block_device_ref *out)
{
    if(!cursor || !out)return -EINVAL;if(out->device)return -EBUSY;
    int result=-ENOENT;uint64_t flags;kernel_spin_lock_irqsave(&device_lock,&flags);
    for(struct block_device *at=devices;at;at=at->next) {
        if(at->serial<=*cursor)continue;
        int found=device_get_locked(at,out);
        if(found==-ENODEV)continue;
        result=found;if(!found)*cursor=at->serial;break;
    }
    kernel_spin_unlock_irqrestore(&device_lock,flags);return result;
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
    struct module *owner=device->registration->owner;
    uint64_t flags;kernel_spin_lock_irqsave(&device_lock,&flags);--device->users;
    struct block_device *retire = NULL;
    if (device->autoclear && device->linked && !device->users) retire = device;
    if (retire) device_unlink_locked(retire);
    kernel_spin_unlock_irqrestore(&device_lock,flags);
    if (retire) {
        device_put(retire);
        devtmpfs_notify();
    }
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
    *out=reference->device->registration->info;
    out->blocks = bdev_nr_sectors(reference->device) / (out->block_size >> SECTOR_SHIFT);
    if (bdev_read_only(reference->device)) out->flags |= BLOCK_DEVICE_READ_ONLY;
    return 0;
}

/** @brief Return the registration identity retained by an open device token.
 * @param reference Borrowed token whose caller retains the device lifetime.
 * @return Nonzero immutable registration serial, or zero for an empty token.
 * Disconnection preserves this identity. No callbacks, locks or allocation.
 */
uint64_t block_device_sequence(const struct block_device_ref *reference)
{
    return reference && reference->device ? reference->device->serial : 0;
}
EXPORT_SYMBOL(block_device_sequence);

uint64_t block_device_lookup_generation(const struct block_device_ref *reference)
{
    if(!reference || !reference->device)return 0;
    uint64_t flags;kernel_spin_lock_irqsave(&device_lock,&flags);
    uint64_t generation=device_active_locked(reference->device) ? reference->device->lookup_generation : 0;
    kernel_spin_unlock_irqrestore(&device_lock,flags);return generation;
}
EXPORT_SYMBOL(block_device_lookup_generation);

/* The native caller holds both the disk and the executing provider. A driver
 * must complete this attempt before returning, including BLK_STS_AGAIN.
 * Pending DMA owns its own storage across a task continuation. */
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
    kernel_spin_lock_irqsave(&device_lock, &flags);
    if (!device_active_locked(bdev)) {
        kernel_spin_unlock_irqrestore(&device_lock, flags);
        return -ENODEV;
    }
    ++bdev->dispatching;
    kernel_spin_unlock_irqrestore(&device_lock, flags);
    if (bdev->bd_disk->fops->submit_bio)
        bdev->bd_disk->fops->submit_bio(&bio);
    else
        blk_mq_submit_bio(&bio);
    struct completion *drain = NULL;
    kernel_spin_lock_irqsave(&device_lock, &flags);
    if (!--bdev->dispatching) {
        drain = bdev->drain;
        bdev->drain = NULL;
    }
    kernel_spin_unlock_irqrestore(&device_lock, flags);
    if (drain) complete(drain);
    if (!bio.completed)
        return -EIO;
    return bio.native_errno ? bio.native_errno : blk_status_to_errno(bio.bi_status);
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
    uint64_t flags;kernel_spin_lock_irqsave(&device_lock,&flags);
    bool active=device_active_locked(reference->device);
    kernel_spin_unlock_irqrestore(&device_lock,flags);
    if(!active)return -ENODEV;
    const struct block_device_registration *registration=reference->device->registration;
    const struct block_device_info *info=&registration->info;
    uint64_t blocks = bdev_nr_sectors(reference->device) / (info->block_size >> SECTOR_SHIFT);
    if(!count || count>info->max_blocks || first>=blocks || count>blocks-first ||
       (uint64_t)count*info->block_size>SIZE_MAX)return -EINVAL;
    if (write && bdev_read_only(reference->device)) return -EROFS;
    if(!module_execution_get(registration->owner))return -ENODEV;
    struct block_device *device = reference->device;
    uint32_t pid = sched_current_pid();
    uint64_t now = time_uptime_ms();
    struct block_io_request local = {
        .first = first, .count = count, .pid = pid, .write = write, .started = now};
    kernel_spin_lock_irqsave(&device_lock, &flags);
    int admission = !device_active_locked(device) ? -ENODEV :
        write && device->mapped ? -EROFS : 0;
    if (admission) {
        kernel_spin_unlock_irqrestore(&device_lock, flags);
        module_execution_put(registration->owner);
        return admission;
    }
    /* Advance before transport entry, including partial/error/retry writes.
     * Direct .ko users of block_device_write cannot bypass name invalidation. */
    if(write && !++device->lookup_generation)++device->lookup_generation;
    struct block_io_request *request = device->requests;
    while (request && (request->pid != pid || request->first != first || request->count != count ||
                       request->write != write))
        request = request->next;
    bool retained = request != NULL;
    if (!request) {
        request = &local;
        statistics_settle(device, now);
        ++device->statistics.in_flight;
        request->next = device->requests;
        device->requests = request;
    }
    kernel_spin_unlock_irqrestore(&device_lock, flags);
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
    int result;
    if (device->bd_disk->fops)
        result = submit_transport_bio(device, write ? REQ_OP_WRITE : REQ_OP_READ, first, count, buffer);
    else if (write)
        result = registration->operations->write(registration->context, first, count, buffer);
    else
        result = registration->operations->read(registration->context, first, count, buffer);
    if (result == -EAGAIN && !retained) {
        /* Synchronous I/O needs no accounting allocation. Preserve asynchronous
         * timing when possible; telemetry OOM must not change transport results. */
        struct block_io_request *pending = kernel_malloc(sizeof(*pending));
        if (pending)
            *pending = local;
        now = time_uptime_ms();
        kernel_spin_lock_irqsave(&device_lock, &flags);
        statistics_settle(device, now);
        struct block_io_request **link = &device->requests;
        while (*link && *link != request)
            link = &(*link)->next;
        if (pending) {
            pending->next = request->next;
            *link = pending;
        } else {
            *link = request->next;
            --device->statistics.in_flight;
        }
        kernel_spin_unlock_irqrestore(&device_lock, flags);
    } else if (result != -EAGAIN) {
        now = time_uptime_ms();
        kernel_spin_lock_irqsave(&device_lock, &flags);
        statistics_settle(device, now);
        --device->statistics.in_flight;
        struct block_io_request **link = &device->requests;
        while (*link && *link != request)
            link = &(*link)->next;
        if (*link)
            *link = request->next;
        if (!result) {
            struct block_io_stats *st = &device->statistics;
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
        kernel_spin_unlock_irqrestore(&device_lock, flags);
        if (retained)
            kernel_free(request);
        if (!result) {
            struct task *task = sched_current_task();
            if (task) {
                if (write)
                    task->proc_write_bytes += (uint64_t)count * info->block_size;
                else
                    task->proc_read_bytes += (uint64_t)count * info->block_size;
            }
        }
    }
    module_execution_put(registration->owner);return result;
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
    uint64_t flags;kernel_spin_lock_irqsave(&device_lock,&flags);
    bool active=device_active_locked(reference->device);
    kernel_spin_unlock_irqrestore(&device_lock,flags);
    if(!active)return -ENODEV;
    const struct block_device_registration *registration=reference->device->registration;
    if(!registration->fops && !registration->operations->flush)return 0; /* Validated read-only/write-through. */
    if(!module_execution_get(registration->owner))return -ENODEV;
    int result = registration->fops ? submit_transport_bio(reference->device, REQ_OP_FLUSH, 0, 0, NULL) :
                 registration->operations->flush(registration->context);
    module_execution_put(registration->owner);return result;
}

EXPORT_SYMBOL(register_block_device);
EXPORT_SYMBOL(unregister_block_device);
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
        const struct block_device_registration *r=ref.device->registration;
        if(r->operations && r->operations->cancel && module_execution_get(r->owner)) {
            r->operations->cancel(r->context,pid);module_execution_put(r->owner);
        }
        for (;;) {
            uint64_t flags;
            kernel_spin_lock_irqsave(&device_lock, &flags);
            struct block_device *device = ref.device;
            struct block_io_request **link = &device->requests;
            while (*link && (*link)->pid != pid)
                link = &(*link)->next;
            struct block_io_request *request = *link;
            if (request) {
                statistics_settle(device, time_uptime_ms());
                --device->statistics.in_flight;
                *link = request->next;
            }
            kernel_spin_unlock_irqrestore(&device_lock, flags);
            if (!request)
                break;
            kernel_free(request);
        }
        block_device_put(&ref);
    }
}
EXPORT_SYMBOL(block_device_allocate_number);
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
    kernel_spin_lock_irqsave(&device_lock, &flags);
    statistics_settle(ref->device, time_uptime_ms());
    *out = ref->device->statistics;
    kernel_spin_unlock_irqrestore(&device_lock, flags);
    return 0;
}

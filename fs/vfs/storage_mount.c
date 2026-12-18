/* SPDX-License-Identifier: Apache-2.0 */
#include "storage_backend.h"
#include "../../block/core/storage_internal.h"
#include <linux/errno.h>
#include <reliefnt/fs_type.h>
#include <reliefnt/fuse.h>
#include <reliefnt/heap.h>
#include "mount_internal.h"

/** @brief Commit ownership and masks before exposing a FAT attachment.
 * @param mount Owned detached native mount, retaining its backend context.
 * @param options Borrowed Linux filesystem option string, nullable.
 * @param uid Mounting filesystem user ID. @param gid Mounting filesystem group ID.
 * @param mask Mounting task umask.
 * @return Zero or -EINVAL/-EBUSY.
 * Shared instances accept only identical options. Serialized execution,
 * no graph lock, provider callback, allocation or persistent metadata change.
 */
int storage_mount_fat_options(struct vfs_mount *mount, const char *options,
                              uint32_t uid, uint32_t gid, uint32_t mask)
{
    if (!mount) return -EINVAL;
    struct storage_volume *volume = mount->context;
    if (!volume || (volume->filesystem != STORAGE_FILESYSTEM_FAT32 &&
                    volume->filesystem != STORAGE_FILESYSTEM_EXFAT))
        return options && options[0] ? -EINVAL : 0;
    if (volume->vfs_mounts > 1 && (!options || !options[0])) return 0;
    struct fat_mount_options parsed = {uid, gid, mask & 0777u, mask & 0777u};
    int rc = fat_options_parse(options, &parsed);
    if (rc) return rc;
    const struct fat_mount_options *old = &volume->fat_options;
    if (volume->vfs_mounts > 1 && (old->uid != parsed.uid ||
        old->gid != parsed.gid || old->fmask != parsed.fmask || old->dmask != parsed.dmask)) return -EBUSY;
    volume->fat_options = parsed;
    return 0;
}

/** @brief Destroy an unowned instance and retire its native registry identity.
 * @param volume Exclusive context without mount memberships; nullable.
 * @return Zero or negative busy/purge errno. Caller completed synchronous
 * flush before final mount destruction (unpublished instances need none).
 * Failed purge retains context/code and prevents ID reuse.
 * Execution ownership required, no graph/module lock spans provider cleanup.
 */
static int storage_volume_discard(struct storage_volume *volume)
{
    if(!volume || !volume->ready)return 0;
    if(volume->vfs_mounts)return -EBUSY;
    int rc=storage_inode_purge_volume(volume->volume_id);if(rc)return rc;
    if(g_active_volume==volume)g_active_volume=&g_volumes[STORAGE_VOLUME_ROOT];
    storage_destroy_volume(volume);
    if (volume->volume_id >= STORAGE_RUNTIME_TMPFS_FIRST) {
        /* The RAM backend's page and inode caches are already purged. It
         * owns no disk metadata cache entries or asynchronous I/O slot. */
        storage_unregister_runtime_tmpfs(volume);
        kernel_free(volume);
    } else {
        *volume=(struct storage_volume){0};storage_cache_invalidate();
    }
    return 0;
}

/** @copydoc storage_volume_mount_put */
void storage_volume_mount_put(struct storage_volume *volume)
{
    if(!volume || !volume->vfs_mounts)return;
    if(--volume->vfs_mounts || !volume->vfs_managed)return;
    int rc=storage_volume_discard(volume);
    if(rc)console_error("[vfs] final backend cleanup retained volume=%u error=%d\n",volume->volume_id,rc);
}

/** @copydoc storage_new_tmpfs_mount */
int storage_new_tmpfs_mount(const char *source,uint64_t flags,const char *options,
                               uint32_t uid,uint32_t gid,struct vfs_mount **out)
{
    if(!out)return -EINVAL;*out=NULL;
    const uint64_t supported=MS_RDONLY|MS_NOSUID|MS_NODEV|MS_NOEXEC|MS_SYNCHRONOUS|MS_DIRSYNC|
        MS_NOATIME|MS_NODIRATIME|MS_RELATIME|MS_STRICTATIME|MS_LAZYTIME;
    if(flags&~supported)return -EOPNOTSUPP;
    struct storage_volume *volume=kernel_malloc(sizeof(*volume));
    if(!volume)return -ENOMEM;
    *volume=(struct storage_volume){.kind=STORAGE_VOLUME_ANONYMOUS,
        .filesystem=STORAGE_FILESYSTEM_TMPFS,.fs_ops=&storage_tmpfs_ops,.mount_flags=flags};
    int rc=storage_register_runtime_tmpfs(volume);
    if(!rc) {
        rc=tmpfs_new(volume->volume_id,flags,options,uid,gid,&volume->tmpfs);
        if(rc)storage_unregister_runtime_tmpfs(volume);
    }
    if(rc){kernel_free(volume);return rc;}
    volume->ready=true;
    /* The constructor owns the context until both the mount and its source
     * description exist. Error puts drop pins but cannot free it underneath us. */
    rc=storage_create_vfs_mount(volume,NULL,out);
    if(!rc)rc=vfs_mount_set_source(*out,source && source[0] ? source : "none");
    if(rc) {
        vfs_mount_put(*out);*out=NULL;
        int cleanup=storage_volume_discard(volume);if(cleanup)return cleanup;
    } else volume->vfs_managed=true;
    return rc;
}

/** @brief Construct/reuse ISO9660 from an independently registered optical device.
 * @param disk_id Stable flagged optical ID. @param filesystem Optional requested
 * type, iso9660 when present. @param flags Requested VFS attachment policy.
 * @param out Required empty detached mount output, remains empty on error.
 * @return Zero or type/lookup/read/allocation errno. Execution ownership; exact
 * device reference precedes parser I/O, each new instance independently pins
 * its filesystem and block owner. All failed constructors retire both references
 * without touching a preexisting mounted instance. No callback lock spans I/O.
 */
static int storage_new_optical_mount(uint32_t disk_id,const char *filesystem,uint64_t flags,struct vfs_mount **out)
{
    if(filesystem && __builtin_strcmp(filesystem,"iso9660"))return -EINVAL;
    struct block_device_ref ref={0};int rc=storage_disk_block_get(disk_id,&ref);if(rc)return rc;
    struct block_device_info info;rc=block_device_info(&ref,&info);
    if(!rc && (!(info.flags&BLOCK_DEVICE_OPTICAL) || info.block_size!=2048))rc=-ENODEV;
    struct storage_volume *volume=NULL;bool created=false;
    for(uint32_t i=0;!rc && i<STORAGE_MAX_VOLUMES;++i)
        if(g_volumes[i].ready && g_volumes[i].device_ref.device==ref.device &&
           g_volumes[i].filesystem==STORAGE_FILESYSTEM_ISO9660){volume=&g_volumes[i];break;}
    if(!rc && !volume) {
        uint32_t slot=STORAGE_VOLUME_DYNAMIC_FIRST;
        while(slot<STORAGE_MAX_VOLUMES && g_volumes[slot].ready)++slot;
        if(slot==STORAGE_MAX_VOLUMES)rc=-ENOSPC;
        else {
            volume=&g_volumes[slot];*volume=(struct storage_volume){.volume_id=slot,.mount_flags=flags|MS_RDONLY};
            struct install_disk_state disk={.present=true,.device=info.device};
            rc=storage_volume_from_install_disk(volume,&disk);
            if(!rc)rc=storage_mount_filesystem(volume,"iso9660");
            if(!rc) {
                volume->ready=true;volume->vfs_managed=true;created=true;
                volume->source_disk_id=disk_id;volume->source_partition_index=UINT32_MAX;
            } else {storage_destroy_volume(volume);*volume=(struct storage_volume){0};}
        }
    }
    if(!rc)rc=storage_create_vfs_mount(volume,NULL,out);
    if(!rc)rc=vfs_mount_set_flags(*out,(flags&(VFS_MOUNT_POLICY_MASK|MS_STRICTATIME))|MS_RDONLY);
    if(rc && *out){vfs_mount_put(*out);*out=NULL;}
    if(rc && created && !volume->vfs_mounts) {
        int cleanup=storage_volume_discard(volume);if(cleanup)rc=cleanup;
    }
    block_device_put(&ref);return rc;
}

/** @brief Attach an explicitly typed filesystem to a complete registered disk.
 * @param disk Stable inventory identity. @param filesystem Required provider name.
 * @param flags Validated attachment policy. @param out Required empty mount output.
 * @return Zero or input/busy/type/readonly/provider/allocation errno. Execution
 * ownership required; an exact device pin spans all probes. Existing dev_t/type
 * instances are reused with compatible readonly policy. Failed fresh instances
 * release every native/device reference without affecting another live mount.
 */
static int storage_new_whole_mount(uint32_t disk,const char *filesystem,uint64_t flags,struct vfs_mount **out)
{
    if(!filesystem || !filesystem[0])return -EINVAL;
    int rc=storage_acquire_task_io();if(rc)return rc;
    struct block_device_ref ref={0};rc=storage_disk_block_get(disk,&ref);if(rc)return rc;
    uint64_t device=storage_block_rdev(STORAGE_BLOCK_VOLUME_ID(disk,-1));
    struct storage_volume *volume=NULL;bool created=false;
    for(uint32_t i=0;i<STORAGE_MAX_VOLUMES;++i) {
        struct storage_volume *candidate=&g_volumes[i];
        if(!candidate->ready || candidate->tmpfs || storage_volume_device_number(candidate)!=device)continue;
        if(!candidate->fs_type.type || __builtin_strcmp(candidate->fs_type.type->name,filesystem))rc=-EINVAL;
        else if((candidate->mount_flags^flags)&MS_RDONLY)rc=-EBUSY;
        else volume=candidate;
        break;
    }
    if(!rc && !volume) {
        int busy=storage_disk_block_busy(disk,-1);
        if(busy)rc=busy<0 ? busy : -EBUSY;
        uint32_t slot=STORAGE_VOLUME_DYNAMIC_FIRST;
        while(slot<STORAGE_MAX_VOLUMES && g_volumes[slot].ready)++slot;
        if(!rc && slot==STORAGE_MAX_VOLUMES)rc=-ENOSPC;
        if(!rc) {
            volume=&g_volumes[slot];*volume=(struct storage_volume){.volume_id=slot,.mount_flags=flags};
            rc=storage_mount_whole_filesystem(volume,disk,filesystem);
            if(rc)*volume=(struct storage_volume){0};
            else created=true;
        }
    }
    if(!rc)rc=storage_create_vfs_mount(volume,NULL,out);
    if(!rc)rc=vfs_mount_set_flags(*out,flags&(VFS_MOUNT_POLICY_MASK|MS_STRICTATIME));
    if(rc && *out){vfs_mount_put(*out);*out=NULL;}
    if(rc && created && !volume->vfs_mounts) {
        int cleanup=storage_volume_discard(volume);if(cleanup)rc=cleanup;
    }
    block_device_put(&ref);return rc;
}

/** @brief Attach a VFS membership to the single physical filesystem instance.
 * @param disk Registered disk identifier. @param partition GPT entry index,
 * UINT32_MAX for a whole device (requiring explicit filesystem unless optical).
 * @param filesystem Requested type, nullable for native detection.
 * @param flags Final supported mount policy without operation selectors.
 * @param out Required owned detached mount output, empty on error.
 * @return Zero or negative backend/allocation/policy errno. Reused backends
 * keep managed ownership; failures never discard another live instance. Each
 * returned mount owns its policy; inode/cache lifetime remains shared.
 * Execution ownership required; no graph/module lock spans backend I/O.
 */
int storage_new_block_mount(uint32_t disk,uint32_t partition,const char *filesystem,
                               uint64_t flags,struct vfs_mount **out)
{
    if(!out)return -EINVAL;*out=NULL;
#ifdef CONFIG_FUSE_FS
    if (fuse_disk_busy(disk,(int32_t)partition)) return -EBUSY;
#endif
    const uint64_t supported=MS_RDONLY|MS_NOSUID|MS_NODEV|MS_NOEXEC|MS_SYNCHRONOUS|MS_DIRSYNC|
        MS_NOATIME|MS_NODIRATIME|MS_RELATIME|MS_STRICTATIME|MS_LAZYTIME;
    if(flags&~supported)return -EOPNOTSUPP;
    if(disk&STORAGE_BLOCK_OPTICAL_BIT)
        return partition==UINT32_MAX ? storage_new_optical_mount(disk,filesystem,flags,out) : -EINVAL;
    if(partition==UINT32_MAX) {
        if (filesystem && !__builtin_strcmp(filesystem, "iso9660")) flags |= MS_RDONLY;
        return storage_new_whole_mount(disk,filesystem,flags,out);
    }
    uint32_t slot=0;bool created=false;
    int rc=storage_open_block_partition(disk,partition,filesystem,flags,&slot,&created);if(rc)return rc;
    struct storage_volume *volume=&g_volumes[slot];if(created)volume->vfs_managed=true;
    rc=storage_create_vfs_mount(volume,NULL,out);
    if(!rc)rc=vfs_mount_set_flags(*out,flags&(VFS_MOUNT_POLICY_MASK|MS_STRICTATIME));
    if(rc) {
        vfs_mount_put(*out);*out=NULL;
        /* A failed final finish already owns its membership in the retirement
         * queue. Only an unowned new instance needs direct rollback. */
        if(created && !volume->vfs_mounts) {
            int cleanup=storage_volume_discard(volume);if(cleanup)return cleanup;
        }
    }
    return rc;
}

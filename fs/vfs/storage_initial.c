/* SPDX-License-Identifier: Apache-2.0 */
#include "storage_backend.h"
#include "internal.h"
#include "mount_internal.h"
#include "../../block/core/storage_internal.h"
#include <reliefnt/devfs.h>
#include <reliefnt/procfs.h>
#include <reliefnt/inventory.h>
#include <linux/errno.h>

/* Initial attachments are explicit boot roles in the same actual namespace:
 * root, generated providers, the boot ESP, numbered optical media and shm.
 * Filesystem instances never supply a target pathname. Registered provider
 * factories acquire code ownership before constructing an attachment. */
static int storage_initial_volume(void *context,struct vfs_mount **out)
{return storage_create_vfs_mount(context,NULL,out);}
/** @brief Apply Linux's default access policy to the initial root attachment.
 * @param context Borrowed ready root volume; its raw flags remain unchanged.
 * @param out Required empty output receiving one owned detached mount on success.
 * @return Zero or negative input/provider/policy errno; failure leaves out empty.
 * Exclusive boot execution is required. Read selectors from the raw volume
 * before mount construction consumes STRICTATIME. Match ordinary mount's
 * relatime default and explicit noatime/strictatime priority without changing
 * shared backend state or the policy of boot ESP, optical, or shm attachments.
 * No graph/module lock spans construction; failure retires the temporary mount.
 */
static int storage_initial_root(void *context,struct vfs_mount **out)
{
    if(!out)return -EINVAL;*out=NULL;
    const struct storage_volume *volume=context;if(!volume)return -EINVAL;
    uint64_t flags=volume->mount_flags;
    if(!(flags&MS_NOATIME))flags|=MS_RELATIME;
    if(flags&MS_STRICTATIME)flags&=~(MS_NOATIME|MS_RELATIME);
    int rc=storage_initial_volume(context,out);
    if(!rc) {
        const uint64_t atime=MS_NOATIME|MS_RELATIME;
        uint64_t policy=((*out)->policy&~atime)|(flags&atime);
        rc=vfs_mount_set_flags(*out,policy);
    }
    if(rc){vfs_mount_put(*out);*out=NULL;}
    return rc;
}
/** @brief Attach shared writable device storage before userspace starts.
 * @param context Unused factory context.
 * @param out Receives one detached public devtmpfs mount, empty on failure.
 * @return Zero or negative constructor errno. Exclusive boot execution;
 * rollback releases this attachment while the private backing survives.
 */
static int storage_initial_devtmpfs(void *context,struct vfs_mount **out)
{(void)context;return devtmpfs_create_vfs_mount("devtmpfs",0,NULL,out);}
static int storage_initial_procfs(void *context,struct vfs_mount **out)
{(void)context;return proc_create_vfs_mount(out);}
static int storage_initial_sysfs(void *context,struct vfs_mount **out)
{(void)context;return sysfs_create_vfs_mount(out);}

/** @brief Create the initial sticky /dev/shm as an owned memory mount.
 * @param context Unused factory context.
 * @param out Receives one detached mount, empty on failure.
 * @return Zero or negative constructor errno. Exclusive boot execution;
 * graph rollback or final retirement releases the instance independently of
 * disk slots, just as for later tmpfs mounts.
 */
static int storage_initial_shm(void *context,struct vfs_mount **out)
{
    (void)context;
    return storage_new_tmpfs_mount("tmpfs",MS_NOSUID|MS_NODEV,"size=0,nr_inodes=0,mode=1777",0,0,out);
}

/** @brief Assemble the one initial shared namespace before kernel path users.
 * @param mount_boot_esp Attach the legacy ESP at /boot. The direct systemd
 * root must be free to attach its own ESP and any per-instance bind mount.
 * @return Zero after root/providers/boot attachments and explicit fresh shm
 * are all published, or negative errno after complete assembly rollback. A
 * failed constructor/attachment never publishes a partial system namespace.
 * The shared writable devtmpfs backing survives rollback and later public
 * unmounts; the sticky shm attachment has its own temporary lifetime.
 * The caller owns exclusive boot execution; no graph/module lock spans I/O.
 * Reserved ESP identity and ready optical instances define initial roles.
 * Skip optical attachments when their mountpoint parent is absent; the
 * discovered instance remains available for an explicit mount. No stored
 * mount-path label participates in selection or routing.
 */
int storage_namespace_bootstrap(bool mount_boot_esp)
{
    if(vfs_system_namespace())return -EBUSY;
    if(!g_volumes[0].ready)return -ENODEV;
    struct vfs_boot_mount mounts[STORAGE_MAX_VOLUMES+3]={
        {.target="/dev",.create=storage_initial_devtmpfs},
        {.target="/proc",.create=storage_initial_procfs},
        {.target="/sys",.create=storage_initial_sysfs}
    };
    size_t count=3;uint32_t optical_count=0;
    char optical_targets[STORAGE_MAX_VOLUMES][32];
    if(mount_boot_esp && g_volumes[STORAGE_VOLUME_BOOT].ready)
        mounts[count++]=(struct vfs_boot_mount){.target="/boot",.create=storage_initial_volume,
            .context=&g_volumes[STORAGE_VOLUME_BOOT]};
    for(uint32_t i=STORAGE_VOLUME_DYNAMIC_FIRST;i<STORAGE_MAX_VOLUMES;++i) {
        if(!g_volumes[i].ready || g_volumes[i].filesystem!=STORAGE_FILESYSTEM_ISO9660)continue;
        storage_format_u32(optical_targets[optical_count],sizeof(optical_targets[0]),"/media/cdrom",optical_count,-1);
        mounts[count++]=(struct vfs_boot_mount){.target=optical_targets[optical_count],
            .create=storage_initial_volume,.context=&g_volumes[i],
            .create_directory=true,.skip_missing_target=true};
        ++optical_count;
    }
    mounts[count++]=(struct vfs_boot_mount){.target="/dev/shm",.create=storage_initial_shm};
    return vfs_system_bootstrap(storage_initial_root,&g_volumes[0],mounts,count);
}

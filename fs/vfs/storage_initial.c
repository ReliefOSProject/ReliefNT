/* SPDX-License-Identifier: Apache-2.0 */
#include "storage_backend.h"
#include "internal.h"
#include "mount_internal.h"
#include "../../block/core/storage_internal.h"
#include <reliefnt/devfs.h>
#include <reliefnt/procfs.h>
#include <reliefnt/inventory.h>
#include <linux/errno.h>

/* Registered providers acquire code ownership before constructing an attachment. */
static int storage_initial_volume(void *context,struct vfs_mount **out)
{return storage_create_vfs_mount(context,NULL,out);}
/** @brief Apply Linux's default access policy to the initial root attachment.
 * @param context Borrowed ready root volume; its raw flags remain unchanged.
 * @param out Required empty output receiving one owned detached mount on success.
 * @return Zero or negative input/provider/policy errno; failure leaves out empty.
 * Exclusive boot execution is required. Read selectors from the raw volume
 * before mount construction consumes STRICTATIME. Match ordinary mount's
 * relatime default and explicit noatime/strictatime priority without changing
 * shared backend state or the policy of other attachments.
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
/** @brief Create writable runtime state for a read-only SquashFS live root. */
static int storage_initial_run(void *context,struct vfs_mount **out)
{
    (void)context;
    return storage_new_tmpfs_mount("tmpfs",MS_NOSUID|MS_NODEV,"size=0,nr_inodes=0,mode=0755",0,0,out);
}
/** @brief Create the world-writable temporary directory for a live root. */
static int storage_initial_tmp(void *context,struct vfs_mount **out)
{
    (void)context;
    return storage_new_tmpfs_mount("tmpfs",MS_NOSUID|MS_NODEV,"size=0,nr_inodes=0,mode=1777",0,0,out);
}

int storage_mount_boot_image_root(uint64_t device)
{
    if (!device) return 0;
    storage_boot_reset();
    uint32_t disk = 0;
    while (disk < g_install_disk_count &&
           (!g_install_disks[disk].present || g_install_disks[disk].device != device)) {
        ++disk;
    }
    if (disk >= g_install_disk_count) return -ENODEV;
    struct storage_volume *root = &g_volumes[STORAGE_VOLUME_ROOT];
    root->volume_id = STORAGE_VOLUME_ROOT;
    root->mount_flags = MS_RDONLY;
    int rc = storage_mount_whole_filesystem(root, disk, "squashfs");
    if (rc) {
        storage_memzero(root, sizeof(*root));
        g_active_volume = &g_volumes[STORAGE_VOLUME_ROOT];
        return rc;
    }
    g_active_volume = root;
    console_info("[reliefnt] storage ready transport=ram root=squashfs device=ram%u\n",
                 g_install_disks[disk].name_index);
    return 1;
}

/** @brief Publish the initial root and virtual system filesystems.
 * @return Zero or negative errno with no partial namespace on failure.
 * The caller owns exclusive boot execution and no VFS locks span provider I/O.
 */
int storage_namespace_bootstrap(void)
{
    if(vfs_system_namespace())return -EBUSY;
    if(!g_volumes[0].ready)return -ENODEV;
    struct vfs_boot_mount mounts[6]={
        {.target="/dev",.create=storage_initial_devtmpfs},
        {.target="/proc",.create=storage_initial_procfs},
        {.target="/sys",.create=storage_initial_sysfs},
        {.target="/dev/shm",.create=storage_initial_shm},
    };
    uint32_t mount_count = sizeof(mounts) / sizeof(mounts[0]);
    if (g_volumes[STORAGE_VOLUME_ROOT].filesystem == STORAGE_FILESYSTEM_SQUASHFS) {
        mounts[mount_count++] = (struct vfs_boot_mount){.target="/run",.create=storage_initial_run};
        mounts[mount_count++] = (struct vfs_boot_mount){.target="/tmp",.create=storage_initial_tmp};
    }
    return vfs_system_bootstrap(storage_initial_root,&g_volumes[0],mounts,mount_count);
}

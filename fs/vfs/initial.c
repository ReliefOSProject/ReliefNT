/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/nsproxy.h>
#include "mount_internal.h"
#include <reliefnt/permissions.h>
#include <reliefnt/export.h>
#include <linux/stat.h>

static struct mnt_namespace system_namespace;
static bool system_published;

/** @brief Borrow the published initial namespace without taking a reference.
 * @return Shared live namespace, or NULL before publication/after teardown.
 * Caller owns execution; no allocation, lock or callback occurs. Paths retain
 * their own mounts independently of this borrowed namespace pointer.
 */
struct mnt_namespace *vfs_system_namespace(void)
{return system_published && system_namespace.root ? &system_namespace : NULL;}

EXPORT_SYMBOL(vfs_system_namespace);

/** @brief Resolve an initial attachment and optionally create its final target.
 * @param root Retained shared namespace root, borrowed for synchronous lookup.
 * @param request Borrowed boot descriptor, valid for this call.
 * @param point Empty output receiving an owned directory path, only left empty
 * on success if this descriptor opted into skipping an absent target.
 * @return Zero or negative lookup/type/creation errno. Existing metadata is
 * preserved; a new target is root-owned 0755. Only ENOENT from lookup may be
 * skipped. All temporary paths retire on failure; a successfully created empty
 * directory may remain. Exclusive boot execution; no locks span callbacks.
 */
static int initial_mountpoint(const struct path *root,
                              const struct vfs_boot_mount *request,struct path *point)
{
    struct vfs_lookup_policy policy={.flags=VFS_LOOKUP_FOLLOW|
        (request->create_directory ? VFS_LOOKUP_MISSING : 0)};
    struct vfs_lookup_result found={0};
    int rc=vfs_path_resolve(&system_namespace,root,root,request->target,&policy,&found);
    if(rc==-ENOENT && request->skip_missing_target)return 0;
    if(!rc && found.missing) {
        const struct reliefos_permissions mode={0755,0,0};
        rc=vfs_path_create_node(&found.path,found.last,S_IFDIR,&mode,NULL,point);
    } else if(!rc) {
        *point=found.path;found.path=(struct path){0};
    }
    vfs_path_put(&found.path);
    if(!rc && vfs_path_node(point)->type!=RELIEFOS_FS_TYPE_DIR)rc=-ENOTDIR;
    if(rc)vfs_path_put(point);
    return rc;
}

/** @brief Publish one initial namespace after all actual attachments succeed.
 * @param create_root Factory transferring a detached owned root on success.
 * @param root_context Borrowed factory context.
 * @param mounts Ordered borrowed descriptors; parents precede children.
 * @param count Descriptor count; zero permits NULL mounts.
 * @return Zero or the original negative assembly errno. Failures release all
 * graph-owned paths and attempt final backend teardown. Failed finishes remain
 * on the retry queue; created empty directories may remain. An existing graph
 * returns EBUSY. Exclusive boot execution; no graph/module lock spans I/O.
 */
int vfs_system_bootstrap(int (*create_root)(void *,struct mount **),void *root_context,
                            const struct vfs_boot_mount *mounts,size_t count)
{
    if(system_namespace.root)return -EBUSY;
    if(!create_root || (count && !mounts))return -EINVAL;
    for(size_t i=0;i<count;++i)
        if(!mounts[i].create || !mounts[i].target || mounts[i].target[0]!='/')return -EINVAL;
    system_published=false;
    struct mount *mount=NULL;
    int rc=create_root(root_context,&mount);
    if(!rc)rc=vfs_namespace_init(&system_namespace,mount);
    vfs_mount_put(mount);
    for(size_t i=0;!rc && i<count;++i) {
        struct path root={0},point={0};
        rc=vfs_namespace_root(&system_namespace,&root);
        if(!rc)rc=initial_mountpoint(&root,&mounts[i],&point);
        if(!rc && !vfs_path_valid(&point)){vfs_path_put(&root);continue;}
        mount=NULL;
        if(!rc)rc=mounts[i].create(mounts[i].context,&mount);
        if(!rc)rc=vfs_mount_attach(&system_namespace,mount,&point);
        vfs_mount_put(mount);vfs_path_put(&point);vfs_path_put(&root);
    }
    if(rc) {
        vfs_namespace_abort_bootstrap(&system_namespace);
        return rc;
    }
    mnt_ns_tree_add(&system_namespace);
    init_nsproxy.mnt_ns = &system_namespace;
    get_mnt_ns(init_nsproxy.mnt_ns);
    system_published=true;return 0;
}

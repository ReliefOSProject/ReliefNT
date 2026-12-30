#include <reliefnt/devfs.h>
#include <reliefnt/export.h>
#include <reliefnt/permissions.h>
#include <reliefnt/storage.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/heap.h>
#include <reliefnt/posix_acl.h>
#include <linux/mount.h>
#include <linux/kdev_t.h>
#include <drm/drm_ioctl.h>
#include <linux/cred.h>

/** @brief Find a GID in the sorted immutable supplementary group list.
 * @param groups Borrowed optional group list. @param gid Group to find.
 * @return True if present. Bounded logarithmic search with no locking or I/O.
 */
int groups_search(const struct group_info *groups, kgid_t target)
{
    uint32_t gid = __kgid_val(target);
    uint32_t lo=0,hi=groups ? groups->ngroups : 0;
    while(lo<hi) {
        uint32_t mid=lo+(hi-lo)/2;
        if(groups->gid[mid].val==gid)return true;
        if(groups->gid[mid].val<gid)lo=mid+1;
        else hi=mid;
    }
    return false;
}

EXPORT_SYMBOL(groups_search);

/** @brief Allocate an unpublished list of kernel GIDs with one owned reference. */
struct group_info *groups_alloc(int count)
{
    if ((unsigned)count > 65536u) return NULL;
    struct group_info *groups = kernel_malloc_accounted(sizeof(*groups) + (size_t)count * sizeof(kgid_t));
    if (!groups) return NULL;
    refcount_set(&groups->usage, 1);
    groups->ngroups = count;
    return groups;
}
EXPORT_SYMBOL(groups_alloc);

void groups_free(struct group_info *groups)
{
    kernel_free(groups);
}
EXPORT_SYMBOL(groups_free);

/** @brief Sort before publication, preserving duplicate supplementary GIDs. */
void groups_sort(struct group_info *groups)
{
    if (groups->ngroups < 2) return;
    uint32_t count = groups->ngroups;
    /* Linux exposes the sorted supplementary list, retaining duplicates.
     * Heapsort bounds work for the full NGROUPS_MAX input. */
    for (uint32_t i = 1; i < count; ++i) {
        uint32_t child = i;
        while (child && groups->gid[(child - 1) / 2].val < groups->gid[child].val) {
            uint32_t parent = (child - 1) / 2, tmp = groups->gid[parent].val;
            groups->gid[parent].val = groups->gid[child].val; groups->gid[child].val = tmp;
            child = parent;
        }
    }
    for (uint32_t end = count - 1; end; --end) {
        uint32_t tmp = groups->gid[0].val; groups->gid[0].val = groups->gid[end].val; groups->gid[end].val = tmp;
        uint32_t parent = 0;
        while (parent * 2 + 1 < end) {
            uint32_t child = parent * 2 + 1;
            if (child + 1 < end && groups->gid[child].val < groups->gid[child + 1].val) ++child;
            if (groups->gid[parent].val >= groups->gid[child].val) break;
            tmp = groups->gid[parent].val; groups->gid[parent].val = groups->gid[child].val; groups->gid[child].val = tmp;
            parent = child;
        }
    }
}
EXPORT_SYMBOL(groups_sort);

/** @brief Replace a prepared or execution-owned group list, retaining before release. */
void set_groups(struct cred *cred, struct group_info *groups)
{
    struct group_info *old = cred->group_info;
    cred->group_info = get_group_info(groups);
    put_group_info(old);
}
EXPORT_SYMBOL(set_groups);

/**
 * @brief Check filesystem or real primary and supplementary group membership.
 * @param task Borrowed task credentials, NULL for the kernel root-group default.
 * @param gid Group identity to compare.
 * @param real_ids Use the real primary gid instead of fsgid when true.
 * @return True for a matching group; a NULL task matches only gid zero.
 * @par Context
 * Execution-owned credential snapshot; no reference, allocation, user access or capability override.
 */
bool task_in_group(const struct task_struct *task, uint32_t gid, bool real_ids)
{
    if (!task) return !gid;
    uint32_t primary = real_ids ? task->gid : task->fsgid;
    return gid==primary || groups_search(task->groups, KGIDT_INIT(gid));
}

void task_groups_retain(struct group_info *groups)
{
    (void)get_group_info(groups);
}

/** @copydoc task_groups_put */
void task_groups_put(struct group_info *groups)
{
    put_group_info(groups);
}

/** @brief Clear the task's supplementary group list and drop its reference.
 * @param task Borrowed task whose credentials the caller owns.
 */
void task_groups_release(struct task_struct *task)
{
    struct group_info *groups = task->groups;
    task->groups = NULL;
    task_groups_put(groups);
}

/** @copydoc task_groups_set */
int task_groups_set(struct task_struct *task, const uint32_t *ids, uint32_t count)
{
    return task_groups_set_mapped(task, NULL, ids, count);
}

/** @copydoc task_groups_set_mapped */
int task_groups_set_mapped(struct task_struct *task, const struct user_namespace *ns,
                           const uint32_t *ids, uint32_t count)
{
    if (!task || count > 65536u) return -RELIEFOS_EINVAL;
    struct group_info *groups = NULL;
    if (count) {
        groups = groups_alloc((int)count);
        if (!groups) return -RELIEFOS_ENOMEM;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t id;
            __builtin_memcpy(&id, (const char *)ids + (size_t)i * sizeof(id), sizeof(id));
            id = user_namespace_id_to_kernel(ns, true, id);
            if (id == UINT32_MAX) { put_group_info(groups); return -RELIEFOS_EINVAL; }
            groups->gid[i].val = id;
        }
        groups_sort(groups);
    }
    set_groups(&task->cred_view, groups);
    put_group_info(groups);
    return 0;
}

static struct {
    bool used;
    uint32_t kind, volume;
    struct reliefos_permissions value;
} device_modes[128];

static int device_metadata(const struct storage_node *node,
                           struct reliefos_permissions *value, bool write)
{
    unsigned free_slot = 128;
    for (unsigned i = 0; i < 128; ++i) {
        if (!device_modes[i].used) { if (free_slot == 128) free_slot = i; continue; }
        if (device_modes[i].kind == node->first_cluster && device_modes[i].volume == node->volume_id) {
            if (write) device_modes[i].value = *value;
            else *value = device_modes[i].value;
            return 0;
        }
    }
    if (!write) {
        uint32_t mode = node->type == RELIEFOS_FS_TYPE_DIR ? 0755 : 0666;
        if ((node->flags & STORAGE_NODE_FLAG_DEV_BLOCK) || node->first_cluster == STORAGE_DEV_KIND_CHARDEV)
            mode = devtmpfs_node_mode(node);
        uint32_t gid = 0;
        if (node->first_cluster == STORAGE_DEV_KIND_CHARDEV &&
            MAJOR(new_decode_dev(node->volume_id)) == DRM_MAJOR) {
            mode = 0660;
            gid = 44; /* Linux video group. */
        }
        *value = (struct reliefos_permissions){mode, 0, gid};
        return 0;
    }
    if (free_slot == 128) return -RELIEFOS_ENOSPC;
    device_modes[free_slot].used = true;
    device_modes[free_slot].kind = node->first_cluster;
    device_modes[free_slot].volume = node->volume_id;
    device_modes[free_slot].value = *value;
    return 0;
}

int fs_virtual_permissions(const char *intrinsic,const struct storage_node *node,
                              struct reliefos_permissions *value,bool write)
{
    if(!intrinsic || !node || !value)return -RELIEFOS_EINVAL;
    if(node->flags&STORAGE_NODE_FLAG_DEV_LINK) {
        if(write)return -RELIEFOS_EROFS;
        *value=(struct reliefos_permissions){0777,0,0};return 0;
    }
    if(node->flags&(STORAGE_NODE_FLAG_DEV_NODE|STORAGE_NODE_FLAG_DEV_DIR))
        return device_metadata(node,value,write);
    if(!(node->flags&(STORAGE_NODE_FLAG_PROC|STORAGE_NODE_FLAG_SYSFS)))return -RELIEFOS_EOPNOTSUPP;
    if(write)return -RELIEFOS_EROFS;
    uint32_t mode=node->type==RELIEFOS_FS_TYPE_DIR ? 0555 : node->type==RELIEFOS_FS_TYPE_SYMLINK ? 0777 : 0444;
    if(node->flags&STORAGE_NODE_FLAG_SYSFS) {
        const char *base=intrinsic;
        for(const char *p=intrinsic;*p;++p)if(*p=='/')base=p+1;
        if(!__builtin_strcmp(base,"product_serial") || !__builtin_strcmp(base,"product_uuid") ||
           !__builtin_strcmp(base,"board_serial") || !__builtin_strcmp(base,"config"))mode=0400;
    }
    *value=(struct reliefos_permissions){mode,0,0};return 0;
}

/** @copydoc fs_access_credentials */
struct fs_access_cred fs_access_credentials(const struct task_struct *task,bool real_ids)
{
    if(!task)return (struct fs_access_cred){.caps=UINT64_MAX};
    return (struct fs_access_cred){.uid=real_ids ? task->uid : task->fsuid,
        .gid=real_ids ? task->gid : task->fsgid,.groups=task->groups,
        .caps=real_ids ? ((task->user_ns || task->uid) ? 0 : task->cap_permitted) : task_initial_capabilities(task)};
}

/** @brief Check DAC override capabilities after ordinary permission denial. */
static bool fs_permissions_override(const struct fs_access_cred *cred,bool directory,
                                    uint32_t mode,uint32_t access)
{
    if ((cred->caps & (1ULL << CAP_DAC_OVERRIDE)) &&
        (!(access & FS_ACCESS_EXEC) || directory || (mode & 0111u))) return true;
    return (cred->caps & (1ULL << CAP_DAC_READ_SEARCH)) &&
        (directory ? !(access & FS_ACCESS_WRITE) : access == FS_ACCESS_READ);
}

/** @copydoc fs_permissions_check_mode */
int fs_permissions_check_mode(const struct fs_access_cred *cred,bool directory,
                              const struct reliefos_permissions *value,uint32_t access)
{
    uint32_t shift=cred->uid==value->uid ? 6 :
        cred->gid==value->gid || groups_search(cred->groups, KGIDT_INIT(value->gid)) ? 3 : 0;
    if (((value->mode >> shift) & access) == access ||
        fs_permissions_override(cred,directory,value->mode,access)) return 0;
    return -RELIEFOS_EACCES;
}

/** @brief Enforce an access ACL for a caller outside the owning-user class.
 * @param acl Validated provider ACL. @param length Size of the xattr.
 * @param cred Stable effective or real DAC credentials.
 * @param value Inode ownership and mode. @param access Requested rwx bits.
 * @return Zero on grant; EACCES on denial.
 */
static int fs_acl_permission(const struct posix_acl_xattr *acl,uint32_t length,
                             const struct fs_access_cred *cred,const struct reliefos_permissions *value,
                             uint32_t access)
{
    uint32_t count=(length-sizeof(*acl))/sizeof(acl->entries[0]);
    unsigned mask=(value->mode>>3)&7u;
    bool group_found=false;
    for(uint32_t i=1;i<count;++i) {
        const struct posix_acl_entry *entry=&acl->entries[i];
        if(entry->tag==ACL_USER && entry->id==cred->uid)
            return ((entry->perm&mask)&access)==access ? 0 : -RELIEFOS_EACCES;
        if(entry->tag==ACL_GROUP_OBJ || entry->tag==ACL_GROUP) {
            uint32_t group=entry->tag==ACL_GROUP_OBJ ? value->gid : entry->id;
            if(group==cred->gid || groups_search(cred->groups, KGIDT_INIT(group))) {
                group_found=true;
                if(((entry->perm&mask)&access)==access)return 0;
            }
        }
        if(entry->tag==ACL_OTHER)
            return !group_found && (entry->perm&access)==access ? 0 : -RELIEFOS_EACCES;
    }
    return -RELIEFOS_EIO;
}

/** @brief Read and check the native access ACL when it can affect DAC.
 * @return Zero or negative errno. ENODATA means to use ordinary mode bits.
 */
static int fs_check_access_acl(const struct path *path,const struct fs_access_cred *cred,
                              const struct reliefos_permissions *value,uint32_t access)
{
    uint32_t small[33],length=0;
    void *acl=small;
    int rc=vfs_path_getxattr(path,POSIX_ACL_ACCESS_NAME,acl,sizeof(small),&length);
    if(rc==-LINUX_ERANGE && length>sizeof(small)) {
        acl=kernel_malloc(length);
        if(!acl)return -RELIEFOS_ENOMEM;
        rc=vfs_path_getxattr(path,POSIX_ACL_ACCESS_NAME,acl,length,&length);
    }
    if(!rc) {
        if(length<sizeof(struct posix_acl_xattr)+3*sizeof(struct posix_acl_entry))
            rc=-RELIEFOS_EIO;
        else rc=fs_acl_permission(acl,length,cred,value,access);
    }
    if(acl!=small)kernel_free(acl);
    return rc;
}

/** @copydoc fs_permissions_check_path */
int fs_permissions_check_path(const struct task_struct *task,const struct path *path,
                                 uint32_t access,bool real_ids)
{
    const struct storage_node *node=vfs_path_node(path);
    if(!node || access&~(FS_ACCESS_READ|FS_ACCESS_WRITE|FS_ACCESS_EXEC))return -RELIEFOS_EINVAL;
    uint64_t flags=vfs_path_mount_flags(path);
    /* Linux inode_permission enforces readonly for regular files, directories
     * and symlinks; device/FIFO/socket data is not stored on that mount. */
    if((access&FS_ACCESS_WRITE) && (flags&MS_RDONLY) &&
       (node->type==RELIEFOS_FS_TYPE_FILE || node->type==RELIEFOS_FS_TYPE_DIR ||
        node->type==RELIEFOS_FS_TYPE_SYMLINK))return -RELIEFOS_EROFS;
    if(node->type==RELIEFOS_FS_TYPE_FILE && (access&FS_ACCESS_EXEC) && (flags&MS_NOEXEC))return -RELIEFOS_EACCES;
    int ret = vfs_path_access(path, task, access);
    if (ret != -RELIEFOS_EOPNOTSUPP) return ret;
    struct reliefos_permissions value;ret=vfs_path_permissions(path,&value,false);
    if(ret<0)return ret;
    struct fs_access_cred cred=fs_access_credentials(task,real_ids);
    bool directory=node->type==RELIEFOS_FS_TYPE_DIR;
    if(access && cred.uid!=value.uid && (value.mode&0070u) &&
       (node->flags&STORAGE_NODE_FLAG_EXT_FAMILY) && node->type!=RELIEFOS_FS_TYPE_SYMLINK) {
        ret=fs_check_access_acl(path,&cred,&value,access);
        if(ret==-RELIEFOS_EACCES && fs_permissions_override(&cred,directory,value.mode,access))return 0;
        if(ret!=-LINUX_ENODATA && ret!=-RELIEFOS_EOPNOTSUPP)return ret;
    }
    return fs_permissions_check_mode(&cred,directory,&value,access);
}

/** @brief Apply the common chmod policy without performing metadata I/O.
 * @param task Borrowed credentials, NULL for a trusted kernel caller.
 * @param node Borrowed inode type; caller retains its backing object.
 * @param value Caller-owned current metadata, updated only after authorization.
 * @param mode Requested permission and special bits.
 * @return Zero or negative errno. No locks or references are acquired.
 * CAP_FOWNER and CAP_FSETID overrides require initial user namespace authority.
 */
static int chmod_value(const struct task_struct *task,const struct storage_node *node,
                       struct reliefos_permissions *value,uint32_t mode)
{
    if (task && task->fsuid != value->uid && !(task_initial_capabilities(task) & (1ULL << CAP_FOWNER)))
        return -RELIEFOS_EPERM;
    if (node->type == RELIEFOS_FS_TYPE_SYMLINK) return -RELIEFOS_EOPNOTSUPP;
    value->mode = (value->mode & S_IFMT) | (mode & 07777u);
    if (task && !(task_initial_capabilities(task) & (1ULL << CAP_FSETID)) &&
        !task_in_group(task, value->gid, false)) value->mode &= ~02000u;
    return 0;
}

/** @brief Apply the common ownership/set-ID policy without metadata I/O.
 * @param task Borrowed credentials, NULL for a trusted kernel caller.
 * @param node Borrowed inode type with caller-retained lifetime.
 * @param value Caller-owned metadata, updated only after authorization.
 * @param uid New user ID, UINT32_MAX to retain the existing ID.
 * @param gid New group ID, UINT32_MAX to retain the existing ID.
 * @return Zero or negative errno. No locks or references are acquired.
 * A CAP_CHOWN override requires initial user namespace authority.
 */
static int chown_value(const struct task_struct *task,const struct storage_node *node,
                       struct reliefos_permissions *value,uint32_t uid,uint32_t gid)
{
    bool drop_sgid = (value->mode & 02000u) &&
        ((value->mode & 0010u) || (task && !(task_initial_capabilities(task) & (1ULL << CAP_FSETID)) &&
                                 !task_in_group(task, value->gid, false)));
    if (task) {
        bool owner = task->fsuid == value->uid;
        bool chown_cap = (task_initial_capabilities(task) & (1ULL << CAP_CHOWN)) != 0;
        if (uid != UINT32_MAX && (!owner || uid != value->uid) && !chown_cap) return -RELIEFOS_EPERM;
        if (gid != UINT32_MAX && (!owner || (gid != value->gid && !task_in_group(task, gid, false))) &&
            !chown_cap) return -RELIEFOS_EPERM;
        if (node->type != RELIEFOS_FS_TYPE_DIR && ((value->mode & 04000u) || drop_sgid) &&
            !owner && !(task_initial_capabilities(task) & (1ULL << CAP_FOWNER))) return -RELIEFOS_EPERM;
    }
    if (uid != UINT32_MAX) value->uid = uid;
    if (gid != UINT32_MAX) value->gid = gid;
    if (node->type != RELIEFOS_FS_TYPE_DIR) {
        value->mode &= ~04000u;
        if (drop_sgid) value->mode &= ~02000u;
    }
    return 0;
}

/** @brief Change only the admitted implicit virtual endpoint's mode.
 * @param task Borrowed filesystem credentials, NULL for trusted kernel access.
 * @param intrinsic Borrowed provider key, never a namespace lookup operand.
 * @param node Borrowed synthetic inode retained by endpoint admission.
 * @param mode New permission/special bits.
 * @return Zero or negative metadata/type/authorization errno. Common owner,
 * capability and set-ID policy applies; regular disk inodes are unsupported.
 * Execution ownership required; no locks or new inode references are taken.
 */
int fs_virtual_chmod(const struct task_struct *task,const char *intrinsic,
                         const struct storage_node *node,uint32_t mode)
{
    struct reliefos_permissions value;
    int rc=fs_virtual_permissions(intrinsic,node,&value,false);
    if(!rc)rc=chmod_value(task,node,&value,mode);
    if(!rc)rc=fs_virtual_permissions(intrinsic,node,&value,true);
    return rc;
}

/** @brief Change only the admitted implicit virtual endpoint's ownership.
 * @param task Borrowed filesystem credentials, NULL for trusted kernel access.
 * @param intrinsic Borrowed provider key, never a namespace lookup operand.
 * @param node Borrowed synthetic inode retained by endpoint admission.
 * @param uid New user ID, UINT32_MAX retains it.
 * @param gid New group ID, UINT32_MAX retains it.
 * @return Zero or negative metadata/type/authorization errno. Common owner,
 * capability and set-ID policy applies; no disk/name fallback exists. Caller
 * owns execution and endpoint lifetime; no locks or inode refs are acquired.
 */
int fs_virtual_chown(const struct task_struct *task,const char *intrinsic,
                         const struct storage_node *node,uint32_t uid,uint32_t gid)
{
    struct reliefos_permissions value;
    int rc=fs_virtual_permissions(intrinsic,node,&value,false);
    if(!rc)rc=chown_value(task,node,&value,uid,gid);
    if(!rc)rc=fs_virtual_permissions(intrinsic,node,&value,true);
    return rc;
}

int fs_permissions_chmod_path(const struct task_struct *task,const struct path *path,uint32_t mode)
{
    if (!vfs_path_node(path)) return -RELIEFOS_EINVAL;
    if (vfs_path_mount_flags(path) & MS_RDONLY) return -RELIEFOS_EROFS;
    struct reliefos_permissions value;
    int ret = vfs_path_permissions(path,&value,false);
    if (!ret) ret = chmod_value(task,vfs_path_node(path),&value,mode);
    if (!ret) ret = vfs_path_permissions(path,&value,true);
    return ret;
}

int fs_permissions_chown_path(const struct task_struct *task,const struct path *path,uint32_t uid,uint32_t gid)
{
    if (!vfs_path_node(path)) return -RELIEFOS_EINVAL;
    if (vfs_path_mount_flags(path) & MS_RDONLY) return -RELIEFOS_EROFS;
    struct reliefos_permissions value;
    int ret = vfs_path_permissions(path,&value,false);
    if (!ret) ret = chown_value(task,vfs_path_node(path),&value,uid,gid);
    if (!ret) ret = vfs_path_permissions(path,&value,true);
    return ret;
}

/* Native filesystem modules share this core-owned interface; CRC/release
 * checks bind it to the exact kernel, without a stable cross-release API. */
EXPORT_SYMBOL(task_in_group);

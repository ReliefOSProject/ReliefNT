/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/devpts.h>
#include <reliefnt/heap.h>
#include <linux/cred.h>
#include <linux/devpts_fs.h>
#include <linux/err.h>
#include <linux/idr.h>
#include <linux/tty.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/sched.h>
#include <linux/errno.h>
#include <linux/mount.h>
#include <linux/stat.h>
#include <linux/sprintf.h>
#include <linux/statfs.h>
#include "../vfs/mount_internal.h"

#define DEVPTS_ROOT_INO 1u
#define DEVPTS_PTMX_INO 2u

struct devpts_options {
    uint32_t uid, gid, mode, ptmxmode, maximum;
    bool set_uid, set_gid;
};

struct pts_fs_info;
struct devpts_inode {
    struct pts_fs_info *instance;
    struct devpts_inode *next;
    uint64_t ino, references;
    uint32_t number, generation;
    struct path path;
    bool linked;
    struct reliefos_permissions permissions;
};

struct pts_fs_info {
    struct devpts_inode root, ptmx, *slaves;
    struct devpts_options options;
    uint64_t references, flags, device;
    struct ida allocated_ptys;
    struct path root_path;
    unsigned int users;
    uint32_t generation;
    bool reserve;
    uint32_t identity;
};

static const struct vfs_backend_ops devpts_ops;
static uint32_t devpts_next_instance;

/** @brief Encode a Linux dev_t with a full 20-bit minor.
 * @param major Linux device major. @param minor Linux device minor.
 * @return Encoded native Linux device number. */
static uint64_t devpts_device(uint32_t major, uint32_t minor)
{
    return ((uint64_t)major << 8) | (minor & 255u) |
           ((uint64_t)(minor & ~255u) << 12);
}

/** @brief Parse a bounded unsigned option without temporary strings.
 * @param begin First digit. @param end Exclusive token end.
 * @param base Decimal or octal radix. @param limit Largest accepted value.
 * @param out Parsed output on success.
 * @return Zero or negative EINVAL, without changing out on failure. */
static int devpts_unsigned(const char *begin, const char *end, uint32_t base,
                            uint32_t limit, uint32_t *out)
{
    if (begin == end) return -EINVAL;
    uint32_t value = 0;
    for (const char *p = begin; p != end; ++p) {
        uint32_t digit = (uint32_t)(*p - '0');
        if (digit >= base || value > (limit - digit) / base) return -EINVAL;
        value = value * base + digit;
    }
    if (value > limit) return -EINVAL;
    *out = value;
    return 0;
}

/** @brief Reconfigure a copied option set atomically.
 * @param text Nullable comma-separated kernel mount data.
 * @param options Caller-owned candidate, committed only by the caller.
 * @return Zero or negative EINVAL. All mounts are independent instances. */
static int devpts_parse(const char *text, struct devpts_options *options)
{
    if (!text || !*text) return 0;
    while (*text) {
        const char *end = text;
        while (*end && *end != ',') ++end;
        if (text == end) {
            text = end + 1;
            continue;
        }
        const char *equals = text;
        while (equals != end && *equals != '=') ++equals;
        size_t length = (size_t)(equals - text);
        uint32_t value;
        if (length == 11 && !__builtin_memcmp(text, "newinstance", 11) && equals == end) {
            /* Independent instances are unconditional, including old callers. */
        } else {
            if (equals == end) return -EINVAL;
            bool uid = length == 3 && !__builtin_memcmp(text, "uid", 3);
            bool gid = length == 3 && !__builtin_memcmp(text, "gid", 3);
            bool mode = length == 4 && !__builtin_memcmp(text, "mode", 4);
            bool ptmxmode = length == 8 && !__builtin_memcmp(text, "ptmxmode", 8);
            bool maximum = length == 3 && !__builtin_memcmp(text, "max", 3);
            if (!uid && !gid && !mode && !ptmxmode && !maximum) return -EINVAL;
            uint32_t limit = mode || ptmxmode ? 07777u : maximum ? NR_UNIX98_PTY_MAX : UINT32_MAX - 1u;
            int rc = devpts_unsigned(equals + 1, end, mode || ptmxmode ? 8 : 10, limit, &value);
            if (rc) return rc;
            if (uid) { options->uid = value; options->set_uid = true; }
            if (gid) { options->gid = value; options->set_gid = true; }
            if (mode) options->mode = value;
            if (ptmxmode) options->ptmxmode = value;
            if (maximum) options->maximum = value;
        }
        text = *end ? end + 1 : end;
    }
    return 0;
}

/** @brief Export an inode's generation-checked identity without taking a pin.
 * @param inode Borrowed live inode. @param out Borrowed metadata output. */
static void devpts_node(const struct devpts_inode *inode, struct storage_node *out)
{
    bool root = inode->ino == DEVPTS_ROOT_INO;
    *out = (struct storage_node){
        .type = root ? RELIEFOS_FS_TYPE_DIR : RELIEFOS_FS_TYPE_DEVICE,
        .flags = STORAGE_NODE_FLAG_DEVPTS | (root ? 0 : STORAGE_NODE_FLAG_RDEV | STORAGE_NODE_FLAG_DEV_NODE),
        .first_cluster = inode->number,
        .volume_id = inode->generation,
        .mount_generation = inode->instance->identity,
        .entry_id = inode->ino,
    };
}

/** @brief Resolve only identities owned by this instance, including unlinked pins.
 * @param instance Borrowed backend. @param node Borrowed metadata.
 * @return Borrowed inode or NULL for stale/foreign metadata. */
static struct devpts_inode *devpts_find(struct pts_fs_info *instance,
                                       const struct storage_node *node)
{
    if (!node || !(node->flags & STORAGE_NODE_FLAG_DEVPTS) ||
        node->mount_generation != instance->identity) return NULL;
    if (node->entry_id == DEVPTS_ROOT_INO) return &instance->root;
    if (node->entry_id == DEVPTS_PTMX_INO) return &instance->ptmx;
    for (struct devpts_inode *inode = instance->slaves; inode; inode = inode->next) {
        if (inode->ino == node->entry_id && inode->number == node->first_cluster &&
            inode->generation == node->volume_id) return inode;
    }
    return NULL;
}

/** @brief Drop a mount or slave's instance reference under execution ownership.
 * @param instance Owned reference, freed after its last inode and mount retire. */
static void pts_fs_info_put(struct pts_fs_info *instance)
{
    if (!--instance->references) {
        ida_destroy(&instance->allocated_ptys);
        kernel_free(instance);
    }
}

/** @brief Release a slave inode and its owning filesystem reference.
 * @param inode Owned slave pin. The dentry may outlive both endpoints. */
static void devpts_inode_put(struct devpts_inode *inode)
{
    if (--inode->references) return;
    struct pts_fs_info *instance = inode->instance;
    struct devpts_inode **link = &instance->slaves;
    while (*link != inode) link = &(*link)->next;
    *link = inode->next;
    kernel_free(inode);
    pts_fs_info_put(instance);
}

/** @brief Lookup one currently published child in an execution-owned instance.
 * @param context Borrowed instance. @param parent Borrowed directory identity.
 * @param name Child basename. @param out Borrowed metadata output.
 * @return Zero or negative ENOTDIR/ENOENT. No lookup caching is enabled. */
static int devpts_lookup(void *context, const struct storage_node *parent,
                          const char *name, struct storage_node *out)
{
    struct pts_fs_info *instance = context;
    if (devpts_find(instance, parent) != &instance->root) return -ENOTDIR;
    if (!__builtin_strcmp(name, "ptmx")) {
        devpts_node(&instance->ptmx, out);
        return 0;
    }
    uint32_t number;
    size_t length = __builtin_strlen(name);
    if ((length > 1 && name[0] == '0') ||
        devpts_unsigned(name, name + length, 10, NR_UNIX98_PTY_MAX - 1, &number)) return -ENOENT;
    for (struct devpts_inode *inode = instance->slaves; inode; inode = inode->next) {
        if (inode->number == number && inode->linked) {
            devpts_node(inode, out);
            return 0;
        }
    }
    return -ENOENT;
}

/** @brief Acquire an opaque native inode pin under execution ownership.
 * @param context Borrowed backend. @param node Borrowed metadata.
 * @param pin Owned native pin output on success.
 * @return Zero or negative ENOENT. The enclosing mount retains root/ptmx. */
static int devpts_retain(void *context, const struct storage_node *node, void **pin)
{
    struct devpts_inode *inode = devpts_find(context, node);
    if (!inode) return -ENOENT;
    if (inode->ino > DEVPTS_PTMX_INO) ++inode->references;
    *pin = inode;
    return 0;
}

/** @brief Consume a native inode pin after its final dentry retires.
 * @param context Borrowed backend. @param node Borrowed metadata.
 * @param pin Owned pin returned by retain. Root/ptmx live in the mount. */
static void devpts_release_inode(void *context, const struct storage_node *node, void *pin)
{
    (void)context;
    (void)node;
    struct devpts_inode *inode = pin;
    if (inode->ino > DEVPTS_PTMX_INO) devpts_inode_put(inode);
}

/** @brief Compare immutable per-instance inode identities.
 * @param context Borrowed backend. @param left First metadata. @param right Second metadata.
 * @return True for the same live inode, including retained unlinked slaves. */
static bool devpts_same(void *context, const struct storage_node *left,
                         const struct storage_node *right)
{
    struct devpts_inode *inode = devpts_find(context, left);
    return inode && inode == devpts_find(context, right);
}

/** @brief Retire the mount's base reference, allowing legacy-open PTYs to drain.
 * @param context Owned backend mount reference after all VFS pins retire. */
static void devpts_destroy(void *context)
{
    pts_fs_info_put(context);
}

/** @brief Read/update inode permissions after the caller's DAC authorization.
 * @param context Borrowed backend. @param path Borrowed retained inode.
 * @param value Read result or new metadata. @param write Select update.
 * @return Zero or negative ENOENT. Requires execution ownership. */
static int devpts_permissions(void *context, const struct path *path,
                               struct reliefos_permissions *value, bool write)
{
    struct devpts_inode *inode = devpts_find(context, vfs_path_node(path));
    if (!inode) return -ENOENT;
    if (write) inode->permissions = *value;
    else *value = inode->permissions;
    return 0;
}

/** @brief Return stable metadata and instance-local Linux device identity.
 * @param context Borrowed backend. @param path Retained actual inode.
 * @param out Writable stat output. @return Zero or negative ENOENT. */
static int devpts_getattr(void *context, const struct path *path, struct kstat *out)
{
    struct pts_fs_info *instance = context;
    struct devpts_inode *inode = devpts_find(instance, vfs_path_node(path));
    if (!inode) return -ENOENT;
    bool root = inode == &instance->root;
    *out = (struct kstat){
        .dev = new_decode_dev(instance->device), .ino = inode->ino,
        .nlink = root ? 2 : inode->linked ? 1 : 0,
        .mode = (root ? S_IFDIR : S_IFCHR) | inode->permissions.mode,
        .uid.val = inode->permissions.uid, .gid.val = inode->permissions.gid,
        .rdev = root ? 0 : inode->ino > DEVPTS_PTMX_INO ? MKDEV(136, inode->number) : MKDEV(5, 2),
        .blksize = 1024,
    };
    return 0;
}

/** @brief Report the devpts magic and superblock identity.
 * @param context Borrowed backend. @param node Borrowed identity.
 * @param out Writable statfs result. @return Zero or negative ENOENT. */
static int devpts_statfs(void *context, const struct storage_node *node, struct kstatfs *out)
{
    struct pts_fs_info *instance = context;
    if (!devpts_find(instance, node)) return -ENOENT;
    *out = (struct kstatfs){.f_type = 0x1cd1, .f_bsize = 4096, .f_namelen = 255};
    out->f_fsid.val[0] = (int32_t)instance->identity;
    return 0;
}

/** @brief Enumerate ptmx and published slaves using stable monotonic inode cookies.
 * @param context Borrowed backend. @param node Borrowed directory identity.
 * @param cursor Owned iteration cookie. @param entry Writable dirent result.
 * @param flags Current attachment flags, unused.
 * @return One for an entry, zero at end, or negative ENOTDIR. */
static int devpts_readdir(void *context, const struct storage_node *node, uint64_t *cursor,
                           struct reliefos_dir_entry *entry, uint64_t flags)
{
    (void)flags;
    struct pts_fs_info *instance = context;
    if (devpts_find(instance, node) != &instance->root) return -ENOTDIR;
    struct devpts_inode *next = NULL;
    if (*cursor < DEVPTS_PTMX_INO) next = &instance->ptmx;
    else for (struct devpts_inode *inode = instance->slaves; inode; inode = inode->next) {
        if (inode->linked && inode->ino > *cursor && (!next || inode->ino < next->ino)) next = inode;
    }
    if (!next) return 0;
    *entry = (struct reliefos_dir_entry){.type = RELIEFOS_FS_TYPE_DEVICE};
    if (next == &instance->ptmx) __builtin_memcpy(entry->name, "ptmx", 5);
    else {
        char digits[10];
        uint32_t value = next->number, count = 0;
        do { digits[count++] = (char)('0' + value % 10); value /= 10; } while (value);
        for (uint32_t i = 0; i < count; ++i) entry->name[i] = digits[count - i - 1];
    }
    *cursor = next->ino;
    return 1;
}

/** @brief Return shared superblock policy without allocation or I/O.
 * @param context Borrowed instance. @return Shared policy flags. */
static uint64_t devpts_flags(void *context)
{
    return ((struct pts_fs_info *)context)->flags;
}

/** @brief Atomically change options and shared mount policy.
 * @param context Borrowed instance. @param flags New shared policy flags.
 * @param options Optional copied mount data. @return Zero or negative EINVAL.
 * Unspecified options return to defaults and existing slaves retain metadata.
 * Execution ownership is required. */
static int devpts_remount(void *context, uint64_t flags, const char *options)
{
    struct pts_fs_info *instance = context;
    struct devpts_options candidate = {.mode = 0600, .maximum = NR_UNIX98_PTY_MAX};
    int rc = devpts_parse(options, &candidate);
    if (rc) return rc;
    instance->options = candidate;
    instance->ptmx.permissions.mode = candidate.ptmxmode;
    instance->flags = flags & VFS_SUPER_POLICY_MASK;
    return 0;
}

static const struct vfs_backend_ops devpts_ops = {
    .lookup = devpts_lookup, .retain = devpts_retain, .release = devpts_release_inode,
    .same_node = devpts_same, .destroy = devpts_destroy,
    .permissions = devpts_permissions, .getattr = devpts_getattr,
    .statfs = devpts_statfs, .readdir = devpts_readdir,
    .mount_flags = devpts_flags, .remount_options = devpts_remount,
};

/** @brief Construct an owned independent devpts backend and attachment.
 * @param source Optional diagnostic label. @param flags Final mount policy.
 * @param options Optional supported mount data. @param uid Root/ptmx UID.
 * @param gid Root/ptmx GID. @param out Owned detached mount output.
 * @return Zero or negative errno with complete rollback. Execution-owned. */
int devpts_create_vfs_mount(const char *source, uint64_t flags, const char *options,
                            uint32_t uid, uint32_t gid, struct mount **out)
{
    if (!out) return -EINVAL;
    *out = NULL;
    if (flags & ~(VFS_MOUNT_POLICY_MASK | VFS_SUPER_POLICY_MASK | MS_STRICTATIME)) return -EOPNOTSUPP;
    struct devpts_options parsed = {.mode = 0600, .maximum = NR_UNIX98_PTY_MAX};
    int rc = devpts_parse(options, &parsed);
    if (rc) return rc;
    if (devpts_next_instance >= NR_UNIX98_PTY_MAX - 0x10000u - 1u) return -ENOSPC;
    struct pts_fs_info *instance = kernel_malloc(sizeof(*instance));
    if (!instance) return -ENOMEM;
    *instance = (struct pts_fs_info){.options = parsed, .references = 1,
        .flags = flags & VFS_SUPER_POLICY_MASK,
        .identity = ++devpts_next_instance};
    ida_init(&instance->allocated_ptys);
    instance->reserve = !sched_current_task() || !sched_current_task()->user_ns;
    instance->device = devpts_device(0, instance->identity + 0x10000u);
    instance->root = (struct devpts_inode){.instance = instance, .ino = DEVPTS_ROOT_INO,
        .linked = true, .permissions = {0755, uid, gid}};
    instance->ptmx = (struct devpts_inode){.instance = instance, .ino = DEVPTS_PTMX_INO,
        .linked = true, .permissions = {parsed.ptmxmode, uid, gid}};
    struct storage_node root;
    devpts_node(&instance->root, &root);
    rc = vfs_mount_new(&devpts_ops, instance, NULL, &root, out);
    if (rc) { pts_fs_info_put(instance); return rc; }
    rc = vfs_mount_set_flags(*out, flags & ~VFS_SUPER_POLICY_MASK);
    if (!rc) rc = vfs_mount_describe(*out, source && *source ? source : "devpts", "devpts", instance->device);
    if (rc) { vfs_mount_put(*out); *out = NULL; }
    return rc;
}

/** @brief Resolve a devpts ptmx directly or through a legacy device's sibling pts.
 * @param device Borrowed actual device. @param root Borrowed caller root.
 * @param out Owned ptmx path, empty on failure.
 * @return Zero or negative errno. Requires execution ownership. */
static int devpts_resolve_ptmx(const struct path *device, const struct path *root,
                        struct path *out)
{
    if (!out) return -EINVAL;
    *out = (struct path){0};
    if (!vfs_path_node(device)) return -ENODEV;
    if (real_mount(device->mnt)->ops == &devpts_ops) {
        struct pts_fs_info *instance = vfs_path_context(device);
        if (devpts_find(instance, vfs_path_node(device)) != &instance->ptmx) return -ENODEV;
        vfs_path_get(device, out);
        return 0;
    }
    struct mnt_namespace *ns = vfs_path_namespace(device);
    if (!ns || !vfs_path_node(root)) return -ENODEV;
    struct path parent = {0};
    vfs_path_get(device, &parent);
    vfs_path_parent(root, &parent);
    int rc = vfs_path_lookup(ns, root, &parent, "pts/ptmx", VFS_LOOKUP_FOLLOW, out);
    vfs_path_put(&parent);
    if (rc) return rc;
    if (real_mount(out->mnt)->ops == &devpts_ops) {
        struct pts_fs_info *instance = vfs_path_context(out);
        if (devpts_find(instance, vfs_path_node(out)) == &instance->ptmx) return 0;
    }
    vfs_path_put(out);
    return -ENODEV;
}

static unsigned int pty_count;
static unsigned int pty_limit = NR_UNIX98_PTY_DEFAULT;
static unsigned int pty_reserve = NR_UNIX98_PTY_RESERVE;

/** @brief Pin the devpts instance selected by the opened multiplexor. */
struct pts_fs_info *devpts_acquire(struct file *file)
{
    struct task_struct *task = sched_current_task();
    if (!task) return ERR_PTR(-ENODEV);
    struct task_file *opened = task_file_from_filp(file);
    struct path ptmx = {0};
    int rc = devpts_resolve_ptmx(&opened->filp.f_path, &sched_task_paths(task)->root, &ptmx);
    if (rc) return ERR_PTR(rc);
    struct pts_fs_info *fsi = vfs_path_context(&ptmx);
    if (!fsi->users) {
        struct path root = { .mnt = ptmx.mnt, .dentry = ptmx.dentry->parent };
        if (!root.dentry || root.dentry->backend_pin != &fsi->root) {
            vfs_path_put(&ptmx);
            return ERR_PTR(-ENODEV);
        }
        vfs_path_get(&root, &fsi->root_path);
    }
    ++fsi->users;
    ++fsi->references;
    vfs_path_put(&ptmx);
    return fsi;
}

/** @brief Drop a multiplexor's filesystem reference after releasing its index. */
void devpts_release(struct pts_fs_info *fsi)
{
    if (!--fsi->users) vfs_path_put(&fsi->root_path);
    pts_fs_info_put(fsi);
}

/** @brief Pin the matching mount of the slave, even across lazy unmount. */
struct vfsmount *devpts_mntget(struct file *file, struct pts_fs_info *fsi)
{
    struct path *opened = &task_file_from_filp(file)->filp.f_path;
    struct mount *mount = real_mount(fsi->root_path.mnt);
    if (real_mount(opened->mnt) && real_mount(opened->mnt)->ops == &devpts_ops && vfs_path_context(opened) == fsi)
        mount = real_mount(opened->mnt);
    return mntget(&mount->mnt);
}

/** @brief Charge one PTY and allocate the lowest free minor in this instance. */
int devpts_new_index(struct pts_fs_info *fsi)
{
    unsigned int reserved = fsi->reserve ? 0 : pty_reserve;
    if (pty_limit <= reserved || pty_count + 1 >= pty_limit - reserved ||
        !fsi->options.maximum) return -ENOSPC;
    int index = ida_alloc_max(&fsi->allocated_ptys, fsi->options.maximum - 1, GFP_KERNEL);
    if (index >= 0) ++pty_count;
    return index;
}

/** @brief Return the reserved minor after both TTY endpoints have closed. */
void devpts_kill_index(struct pts_fs_info *fsi, int index)
{
    ida_free(&fsi->allocated_ptys, index);
    --pty_count;
}

/** @brief Publish one slave with the mount's mode and the opener's filesystem IDs. */
struct dentry *devpts_pty_new(struct pts_fs_info *fsi, int index, void *priv)
{
    struct devpts_inode *inode = kernel_malloc(sizeof(*inode));
    if (!inode) return ERR_PTR(-ENOMEM);
    *inode = (struct devpts_inode){
        .instance = fsi, .ino = 3u + index, .references = 1, .number = index,
        .generation = ++fsi->generation, .linked = true,
        .permissions = { fsi->options.mode,
            fsi->options.set_uid ? fsi->options.uid : __kuid_val(current_fsuid()),
            fsi->options.set_gid ? fsi->options.gid : __kgid_val(current_fsgid()) },
        .next = fsi->slaves,
    };
    fsi->slaves = inode;
    ++fsi->references;
    char name[16];
    snprintf(name, sizeof(name), "%d", index);
    struct storage_node node;
    devpts_node(inode, &node);
    int rc = vfs_bind_child(&fsi->root_path, name, &node, &inode->path);
    if (rc) {
        devpts_inode_put(inode);
        return ERR_PTR(rc);
    }
    struct dentry *dentry = inode->path.dentry;
    dentry->d_fsdata = priv;
    devpts_inode_put(inode);
    return dentry;
}

/** @brief Resolve an open slave by retained inode identity, including bind aliases. */
void *devpts_get_priv(struct dentry *dentry)
{
    if (!dentry || !(dentry->node.flags & STORAGE_NODE_FLAG_DEVPTS)) return NULL;
    struct devpts_inode *inode = dentry->backend_pin;
    if (!inode || !inode->linked || !inode->path.dentry) return NULL;
    return inode->path.dentry->d_fsdata;
}

/** @brief Unpublish on last master close while retaining metadata for open files. */
void devpts_pty_kill(struct dentry *dentry)
{
    struct devpts_inode *inode = dentry->backend_pin;
    struct path path = inode->path;
    inode->path = (struct path){0};
    inode->linked = false;
    dentry->d_fsdata = NULL;
    dentry->disconnected = true;
    vfs_path_put(&path);
}

/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/nsfs.h>
#include <reliefnt/text_stream.h>
#include <reliefnt/user_namespace.h>
#include <reliefnt/uts.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/pid_namespace.h>
#include <reliefnt/ipc_namespace.h>
#include <reliefnt/cgroup_namespace.h>
#include <linux/sched.h>
#include <linux/stat.h>
#include <linux/statfs.h>
#include "../vfs/mount_internal.h"

#define NSFS_DEVICE 204u
#define NSFS_MAGIC 0x6e736673
#define NSFS_LABEL_BYTES (sizeof("cgroup:[]") + 20u)
/* Linux exposes this reserved inode to userspace for the initial PID namespace. */
#define NSFS_PID_INIT_INO UINT64_C(0xeffffffc)

/** @brief Typed backend capture retaining one namespace until final release. */
struct nsfs_context {
    uint64_t inode;
    uint32_t type;
    union {
        struct vfs_namespace *mount;
        struct user_namespace *user;
        struct uts_namespace *uts;
        struct net_namespace *net;
        struct pid_namespace *pid;
        struct ipc_namespace *ipc;
        struct cgroup_namespace *cgroup;
    } ns;
};

static uint64_t next_inode = 1, initial_user_inode, initial_uts_inode, initial_net_inode,
    initial_ipc_inode, initial_cgroup_inode;

static const struct vfs_backend_ops nsfs_ops;

/** @brief Assign a globally unique inode under sole VFS execution ownership.
 * @param inode Namespace-owned identity, initially zero.
 * @return Stable identity, or zero after the 64-bit allocator is exhausted.
 * Assignment needs no allocation and never reuses a retired identity.
 */
static uint64_t nsfs_identity(uint64_t *inode)
{
    if (!*inode && next_inode) {
        if (next_inode == NSFS_PID_INIT_INO) ++next_inode;
        *inode = next_inode++;
    }
    return *inode;
}

/** @brief Test immutable namespace inode metadata in its own backend. */
static bool nsfs_inode(const struct nsfs_context *context, const struct storage_node *node)
{
    return node->type == RELIEFOS_FS_TYPE_FILE && node->entry_id == context->inode;
}

/** @brief Render a typed namespace identity without allocating a path.
 * @param type Namespace clone flag.
 * @param inode Assigned identity.
 * @param buffer Required output. @param capacity Maximum bytes, without NUL.
 * @return Copied byte count or -EOVERFLOW for an exhausted identity allocator.
 */
static int nsfs_label(uint32_t type, uint64_t inode, char *buffer, size_t capacity)
{
    if (!inode) return -EOVERFLOW;
    struct text_stream text = {.buffer = buffer,
        .capacity = capacity > NSFS_LABEL_BYTES ? NSFS_LABEL_BYTES : (uint32_t)capacity};
    const char *prefix = "mnt:[";
    if (type == CLONE_NEWUSER) prefix = "user:[";
    if (type == CLONE_NEWUTS) prefix = "uts:[";
    if (type == CLONE_NEWNET) prefix = "net:[";
    if (type == CLONE_NEWPID) prefix = "pid:[";
    if (type == CLONE_NEWIPC) prefix = "ipc:[";
    if (type == CLONE_NEWCGROUP) prefix = "cgroup:[";
    text_string(&text, prefix);
    text_unsigned(&text, inode);
    text_string(&text, "]");
    return (int)text.written;
}

/** @copydoc nsfs_readlink */
int nsfs_readlink(struct vfs_namespace *ns, char *buffer, size_t capacity)
{
    if (!ns || !ns->root) return -ENOENT;
    return nsfs_label(CLONE_NEWNS, nsfs_identity(&ns->nsfs_inode), buffer, capacity);
}

/** @copydoc nsfs_user_readlink */
int nsfs_user_readlink(struct user_namespace *ns, char *buffer, size_t capacity)
{
    return nsfs_label(CLONE_NEWUSER,
        nsfs_identity(ns ? &ns->nsfs_inode : &initial_user_inode), buffer, capacity);
}

/** @copydoc nsfs_uts_readlink */
int nsfs_uts_readlink(struct uts_namespace *ns, char *buffer, size_t capacity)
{
    return nsfs_label(CLONE_NEWUTS,
        nsfs_identity(ns ? &ns->nsfs_inode : &initial_uts_inode), buffer, capacity);
}

/** @copydoc nsfs_net_readlink */
int nsfs_net_readlink(struct net_namespace *ns, char *buffer, size_t capacity)
{
    return nsfs_label(CLONE_NEWNET,
        nsfs_identity(ns ? &ns->nsfs_inode : &initial_net_inode), buffer, capacity);
}

int nsfs_pid_readlink(struct pid_namespace *ns, char *buffer, size_t capacity)
{
    return nsfs_label(CLONE_NEWPID,
        ns ? nsfs_identity(&ns->nsfs_inode) : NSFS_PID_INIT_INO, buffer, capacity);
}

/** @copydoc nsfs_ipc_readlink */
int nsfs_ipc_readlink(struct ipc_namespace *ns, char *buffer, size_t capacity)
{
    return nsfs_label(CLONE_NEWIPC,
        nsfs_identity(ns ? &ns->nsfs_inode : &initial_ipc_inode), buffer, capacity);
}

/** @copydoc nsfs_cgroup_readlink */
int nsfs_cgroup_readlink(struct cgroup_namespace *ns, char *buffer, size_t capacity)
{
    return nsfs_label(CLONE_NEWCGROUP,
        nsfs_identity(ns ? &ns->nsfs_inode : &initial_cgroup_inode), buffer, capacity);
}

/** @brief A detached namespace backend has no named children. */
static int nsfs_lookup(void *context, const struct storage_node *parent,
                       const char *name, struct storage_node *out)
{
    (void)context; (void)parent; (void)name; (void)out;
    return -ENOENT;
}

/** @brief Mark an authentic handle inode while its backend retains the scope. */
static int nsfs_retain(void *context, const struct storage_node *node, void **pin)
{
    *pin = NULL;
    if (node->type == RELIEFOS_FS_TYPE_DIR && !node->entry_id) return 0;
    if (!nsfs_inode(context, node)) return -ENOENT;
    *pin = context;
    return 0;
}

/** @brief No per-dentry scope reference is needed while the backend is live. */
static void nsfs_release(void *context, const struct storage_node *node, void *pin)
{
    (void)context; (void)node; (void)pin;
}

/** @brief Compare inode identities in the same retained namespace. */
static bool nsfs_same(void *context, const struct storage_node *a, const struct storage_node *b)
{
    (void)context;
    return a->type == b->type && a->entry_id == b->entry_id;
}

/** @brief Drop the typed namespace capture and allocation outside spinlocks. */
static void nsfs_destroy(void *context)
{
    struct nsfs_context *capture = context;
    if (capture->type == CLONE_NEWUSER) user_namespace_put(capture->ns.user);
    else if (capture->type == CLONE_NEWUTS) uts_namespace_put(capture->ns.uts);
    else if (capture->type == CLONE_NEWNET) net_namespace_put(capture->ns.net);
    else if (capture->type == CLONE_NEWPID) pid_namespace_put(capture->ns.pid);
    else if (capture->type == CLONE_NEWIPC) ipc_namespace_put(capture->ns.ipc);
    else if (capture->type == CLONE_NEWCGROUP) cgroup_namespace_put(capture->ns.cgroup);
    else vfs_namespace_put(capture->ns.mount);
    kernel_free(capture);
}

/** @brief Namespace handles have metadata and ioctls, not a byte stream. */
static int nsfs_read(void *context, const struct storage_node *node, uint64_t offset,
                     void *buffer, uint32_t capacity, uint32_t *read, uint64_t flags)
{
    (void)context; (void)node; (void)offset; (void)buffer; (void)capacity; (void)flags;
    *read = 0;
    return -EINVAL;
}

/** @brief Report immutable root-owned permissions on the synthetic inode. */
static int nsfs_permissions(void *context, const struct vfs_path *path,
                            struct reliefos_permissions *value, bool write)
{
    (void)context;
    if (write) return -EPERM;
    *value = (struct reliefos_permissions){vfs_path_node(path)->type == RELIEFOS_FS_TYPE_DIR ? 0555 : 0444, 0, 0};
    return 0;
}

/** @brief Export the stable namespace inode on the common nsfs device. */
static int nsfs_getattr(void *context, const struct vfs_path *path, struct linux_stat_abi *out)
{
    (void)context;
    int rc = vfs_stat_basic(vfs_path_node(path), out);
    if (rc) return rc;
    struct reliefos_permissions mode;
    nsfs_permissions(context, path, &mode, false);
    out->st_mode |= mode.mode;
    out->st_dev = NSFS_DEVICE;
    return 0;
}

/** @brief Report the nsfs filesystem type without exposing a backing device. */
static int nsfs_statfs(void *context, const struct storage_node *node, struct linux_statfs_abi *out)
{
    (void)context; (void)node;
    *out = (struct linux_statfs_abi){.f_type = NSFS_MAGIC, .f_bsize = 4096,
        .f_frsize = 4096, .f_namelen = VFS_NAME_MAX, .f_fsid = {NSFS_DEVICE, 0}};
    return 0;
}

/** @brief Format a retained namespace inode for /proc/<pid>/fd diagnostics. */
static int nsfs_display(void *context, const struct storage_node *node, char *buffer, size_t capacity)
{
    if (!nsfs_inode(context, node)) return -ENOENT;
    char label[NSFS_LABEL_BYTES];
    const struct nsfs_context *capture = context;
    int length = nsfs_label(capture->type, capture->inode, label, sizeof(label));
    if (length < 0) return length;
    if ((size_t)length >= capacity) return -ENAMETOOLONG;
    __builtin_memcpy(buffer, label, (size_t)length);
    buffer[length] = 0;
    return 0;
}

static const struct vfs_backend_ops nsfs_ops = {
    .lookup = nsfs_lookup, .retain = nsfs_retain, .release = nsfs_release,
    .same_node = nsfs_same, .destroy = nsfs_destroy, .read = nsfs_read,
    .permissions = nsfs_permissions, .getattr = nsfs_getattr, .statfs = nsfs_statfs,
    .display_name = nsfs_display,
};

/** @brief Retain a typed scope and publish its detached handle atomically.
 * @param value Borrowed description of a live namespace with assigned inode.
 * @param out Required empty output receiving one owned path.
 * @return Zero or negative errno. Every failure balances allocations and refs.
 * Execution ownership required; the caller's namespace ownership is retained.
 */
static int nsfs_create_handle(const struct nsfs_context *value, struct vfs_path *out)
{
    if (!out) return -EINVAL;
    *out = (struct vfs_path){0};
    if (!value->inode) return -EOVERFLOW;
    struct nsfs_context *context = kernel_malloc(sizeof(*context));
    if (!context) return -ENOMEM;
    *context = *value;
    if (context->type == CLONE_NEWUSER) user_namespace_get(context->ns.user);
    else if (context->type == CLONE_NEWUTS) uts_namespace_get(context->ns.uts);
    else if (context->type == CLONE_NEWNET) net_namespace_get(context->ns.net);
    else if (context->type == CLONE_NEWPID) pid_namespace_get(context->ns.pid);
    else if (context->type == CLONE_NEWIPC) ipc_namespace_get(context->ns.ipc);
    else if (context->type == CLONE_NEWCGROUP) cgroup_namespace_get(context->ns.cgroup);
    else vfs_namespace_get(context->ns.mount);
    struct storage_node root = {.type = RELIEFOS_FS_TYPE_DIR};
    struct storage_node node = {.type = RELIEFOS_FS_TYPE_FILE,
        .flags = STORAGE_NODE_FLAG_NSFS, .entry_id = context->inode};
    struct vfs_mount *mount;
    int rc = vfs_mount_new(&nsfs_ops, context, NULL, &root, &mount);
    if (rc) { nsfs_destroy(context); return rc; }
    rc = vfs_path_anonymous(mount, &node, out);
    vfs_mount_put(mount);
    return rc;
}

/** @copydoc nsfs_create_path */
int nsfs_create_path(struct vfs_namespace *ns, struct vfs_path *out)
{
    if (!out) return -EINVAL;
    *out = (struct vfs_path){0};
    if (!ns || !ns->root) return -ENOENT;
    const struct nsfs_context value = {.type = CLONE_NEWNS,
        .inode = nsfs_identity(&ns->nsfs_inode), .ns.mount = ns};
    return nsfs_create_handle(&value, out);
}

/** @copydoc nsfs_create_user_path */
int nsfs_create_user_path(struct user_namespace *ns, struct vfs_path *out)
{
    const struct nsfs_context value = {.type = CLONE_NEWUSER,
        .inode = nsfs_identity(ns ? &ns->nsfs_inode : &initial_user_inode), .ns.user = ns};
    return nsfs_create_handle(&value, out);
}

/** @copydoc nsfs_create_uts_path */
int nsfs_create_uts_path(struct uts_namespace *ns, struct vfs_path *out)
{
    const struct nsfs_context value = {.type = CLONE_NEWUTS,
        .inode = nsfs_identity(ns ? &ns->nsfs_inode : &initial_uts_inode), .ns.uts = ns};
    return nsfs_create_handle(&value, out);
}

/** @copydoc nsfs_create_net_path */
int nsfs_create_net_path(struct net_namespace *ns, struct vfs_path *out)
{
    const struct nsfs_context value = {.type = CLONE_NEWNET,
        .inode = nsfs_identity(ns ? &ns->nsfs_inode : &initial_net_inode), .ns.net = ns};
    return nsfs_create_handle(&value, out);
}

int nsfs_create_pid_path(struct pid_namespace *ns, struct vfs_path *out)
{
    const struct nsfs_context value = {.type = CLONE_NEWPID,
        .inode = ns ? nsfs_identity(&ns->nsfs_inode) : NSFS_PID_INIT_INO, .ns.pid = ns};
    return nsfs_create_handle(&value, out);
}

/** @copydoc nsfs_create_ipc_path */
int nsfs_create_ipc_path(struct ipc_namespace *ns, struct vfs_path *out)
{
    const struct nsfs_context value = {.type = CLONE_NEWIPC,
        .inode = nsfs_identity(ns ? &ns->nsfs_inode : &initial_ipc_inode), .ns.ipc = ns};
    return nsfs_create_handle(&value, out);
}

/** @copydoc nsfs_create_cgroup_path */
int nsfs_create_cgroup_path(struct cgroup_namespace *ns, struct vfs_path *out)
{
    const struct nsfs_context value = {.type = CLONE_NEWCGROUP,
        .inode = nsfs_identity(ns ? &ns->nsfs_inode : &initial_cgroup_inode), .ns.cgroup = ns};
    return nsfs_create_handle(&value, out);
}

/** @brief Authenticate provider, retained inode and backend pin together.
 * @param path Borrowed path, nullable. @return Borrowed capture or NULL.
 * Execution ownership and the held path stabilize the entire capture.
 */
static struct nsfs_context *nsfs_path_context(const struct vfs_path *path)
{
    if (!vfs_path_valid(path) || path->mount->ops != &nsfs_ops) return NULL;
    struct nsfs_context *context = path->mount->context;
    return path->dentry->backend_pin == context &&
        nsfs_inode(context, &path->dentry->node) ? context : NULL;
}

/** @copydoc nsfs_path_namespace */
struct vfs_namespace *nsfs_path_namespace(const struct vfs_path *path)
{
    struct nsfs_context *context = nsfs_path_context(path);
    return context && context->type == CLONE_NEWNS ? context->ns.mount : NULL;
}

/** @copydoc nsfs_path_user_namespace */
bool nsfs_path_user_namespace(const struct vfs_path *path, struct user_namespace **out)
{
    struct nsfs_context *context = nsfs_path_context(path);
    *out = NULL;
    if (!context || context->type != CLONE_NEWUSER) return false;
    *out = context->ns.user;
    return true;
}

/** @copydoc nsfs_path_uts_namespace */
bool nsfs_path_uts_namespace(const struct vfs_path *path, struct uts_namespace **out)
{
    struct nsfs_context *context = nsfs_path_context(path);
    *out = NULL;
    if (!context || context->type != CLONE_NEWUTS) return false;
    *out = context->ns.uts;
    return true;
}

/** @copydoc nsfs_path_net_namespace */
bool nsfs_path_net_namespace(const struct vfs_path *path, struct net_namespace **out)
{
    struct nsfs_context *context = nsfs_path_context(path);
    *out = NULL;
    if (!context || context->type != CLONE_NEWNET) return false;
    *out = context->ns.net;
    return true;
}

bool nsfs_path_pid_namespace(const struct vfs_path *path, struct pid_namespace **out)
{
    struct nsfs_context *context = nsfs_path_context(path);
    *out = NULL;
    if (!context || context->type != CLONE_NEWPID) return false;
    *out = context->ns.pid;
    return true;
}

/** @copydoc nsfs_path_ipc_namespace */
bool nsfs_path_ipc_namespace(const struct vfs_path *path, struct ipc_namespace **out)
{
    struct nsfs_context *context = nsfs_path_context(path);
    *out = NULL;
    if (!context || context->type != CLONE_NEWIPC) return false;
    *out = context->ns.ipc;
    return true;
}

/** @copydoc nsfs_path_cgroup_namespace */
bool nsfs_path_cgroup_namespace(const struct vfs_path *path, struct cgroup_namespace **out)
{
    struct nsfs_context *context = nsfs_path_context(path);
    *out = NULL;
    if (!context || context->type != CLONE_NEWCGROUP) return false;
    *out = context->ns.cgroup;
    return true;
}

/** @copydoc nsfs_path_type */
uint32_t nsfs_path_type(const struct vfs_path *path)
{
    struct nsfs_context *context = nsfs_path_context(path);
    return context ? context->type : 0;
}

/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/container_of.h>
#include <linux/compiler.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/statfs.h>
#include <linux/seq_file.h>
#include "vfs/mount_internal.h"
#include <linux/err.h>
#include <linux/rbtree.h>
#include <linux/rwlock.h>
#include <linux/mnt_namespace.h>
#include <linux/nsproxy.h>
#include <linux/proc_ns.h>
#include <linux/sched.h>
#include <linux/user_namespace.h>
#include <linux/file.h>
#include <linux/cred.h>
#include <linux/mm_types.h>
#include <uapi/linux/sched.h>
#include "../kernel/syscall/internal.h"
#include "internal.h"

void put_mnt_ns(struct mnt_namespace *ns)
{
    if (ns && refcount_dec_and_test(&ns->ns.count) && ns->release) ns->release(ns);
}

struct ns_common *from_mnt_ns(struct mnt_namespace *ns)
{
    return ns ? &ns->ns : NULL;
}

static struct mnt_namespace *to_mnt_ns(struct ns_common *ns)
{
    return container_of(ns, struct mnt_namespace, ns);
}

static struct ns_common *mntns_get(struct task_struct *task)
{
    task_lock(task);
    struct mnt_namespace *ns = task->nsproxy ? task->nsproxy->mnt_ns : NULL;
    get_mnt_ns(ns);
    task_unlock(task);
    return from_mnt_ns(ns);
}

static void mntns_put(struct ns_common *ns)
{
    put_mnt_ns(to_mnt_ns(ns));
}

static int mntns_install(struct nsset *set, struct ns_common *common)
{
    struct mnt_namespace *ns = to_mnt_ns(common);
    struct task_struct *task = sched_current_task();
    if (!task || !task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN) ||
        !task_ns_capable(task, task->user_ns, CAP_SYS_CHROOT) ||
        !task_ns_capable(task, ns->user_ns, CAP_SYS_ADMIN)) return -EPERM;
    int ret = sched_task_fs_join_namespace(task, ns);
    if (ret) return ret;
    get_mnt_ns(ns);
    put_mnt_ns(set->nsproxy->mnt_ns);
    set->nsproxy->mnt_ns = ns;
    return 0;
}

static struct user_namespace *mntns_owner(struct ns_common *ns)
{
    return to_mnt_ns(ns)->user_ns;
}

const struct proc_ns_operations mntns_operations = {
    .name = "mnt", .type = CLONE_NEWNS, .get = mntns_get, .put = mntns_put,
    .install = mntns_install, .owner = mntns_owner,
};

static struct rb_root mnt_ns_tree = RB_ROOT;
static DEFINE_RWLOCK(mnt_ns_tree_lock);
static u64 mnt_ns_seq;

void mnt_ns_tree_add(struct mnt_namespace *ns)
{
    write_lock(&mnt_ns_tree_lock);
    ns->seq = ++mnt_ns_seq;
    /* New IDs are always larger than the current maximum. */
    struct rb_node *last = rb_last(&mnt_ns_tree);
    rb_link_node(&ns->mnt_ns_tree_node, last, last ? &last->rb_right : &mnt_ns_tree.rb_node);
    rb_insert_color(&ns->mnt_ns_tree_node, &mnt_ns_tree);
    write_unlock(&mnt_ns_tree_lock);
}

void mnt_ns_tree_remove(struct mnt_namespace *ns)
{
    write_lock(&mnt_ns_tree_lock);
    if (ns->seq) {
        rb_erase(&ns->mnt_ns_tree_node, &mnt_ns_tree);
        RB_CLEAR_NODE(&ns->mnt_ns_tree_node);
        ns->seq = 0;
    }
    write_unlock(&mnt_ns_tree_lock);
}

struct mnt_namespace *__lookup_next_mnt_ns(struct mnt_namespace *ns, bool previous)
{
    struct mnt_namespace *next = ERR_PTR(-ENOENT);
    struct rb_node *node = &ns->mnt_ns_tree_node;
    read_lock(&mnt_ns_tree_lock);
    while ((node = previous ? rb_prev(node) : rb_next(node))) {
        struct mnt_namespace *candidate = rb_entry(node, struct mnt_namespace, mnt_ns_tree_node);
        if (!task_ns_capable(sched_current_task(), candidate->user_ns, CAP_SYS_ADMIN)) continue;
        if (!refcount_inc_not_zero(&candidate->ns.count)) continue;
        next = candidate;
        break;
    }
    read_unlock(&mnt_ns_tree_lock);
    return next;
}

struct mnt_namespace *lookup_mnt_ns(u64 id)
{
    struct mnt_namespace *found = NULL;
    read_lock(&mnt_ns_tree_lock);
    struct rb_node *node = mnt_ns_tree.rb_node;
    while (node) {
        struct mnt_namespace *ns = rb_entry(node, struct mnt_namespace, mnt_ns_tree_node);
        if (id == ns->seq) {
            if (refcount_inc_not_zero(&ns->ns.count)) found = ns;
            break;
        }
        node = id < ns->seq ? node->rb_left : node->rb_right;
    }
    read_unlock(&mnt_ns_tree_lock);
    return found;
}

/* The VFS writer serializes link, move and unlink. Moving an attachment
 * within a namespace keeps the key and hence the enumeration cursor valid. */
void mnt_add_to_ns(struct mnt_namespace *ns, struct mount *mount)
{
    struct rb_node **link = &ns->mounts.rb_node, *parent = NULL;
    while (*link) {
        parent = *link;
        struct mount *other = rb_entry(parent, struct mount, mnt_node);
        link = mount->mnt_id_unique < other->mnt_id_unique ? &parent->rb_left : &parent->rb_right;
    }
    rb_link_node(&mount->mnt_node, parent, link);
    rb_insert_color(&mount->mnt_node, &ns->mounts);
    mount->mnt.mnt_flags |= MNT_ONRB;
    ++ns->nr_mounts;
}

void mnt_remove_from_ns(struct mount *mount)
{
    struct mnt_namespace *ns = mount->mnt_ns;
    rb_erase(&mount->mnt_node, &ns->mounts);
    RB_CLEAR_NODE(&mount->mnt_node);
    mount->mnt.mnt_flags &= ~MNT_ONRB;
    --ns->nr_mounts;
}

static struct mount *find_mount_id(struct mnt_namespace *ns, u64 id)
{
    struct rb_node *node = ns->mounts.rb_node;
    while (node) {
        struct mount *mount = rb_entry(node, struct mount, mnt_node);
        if (id == mount->mnt_id_unique) return mount;
        node = id < mount->mnt_id_unique ? node->rb_left : node->rb_right;
    }
    return NULL;
}

static struct rb_node *first_mount_after(struct mnt_namespace *ns, u64 id, bool reverse)
{
    if (!id) return reverse ? rb_last(&ns->mounts) : rb_first(&ns->mounts);
    struct rb_node *node = ns->mounts.rb_node, *best = NULL;
    while (node) {
        u64 key = rb_entry(node, struct mount, mnt_node)->mnt_id_unique;
        if (reverse ? key < id : key > id) {
            best = node;
            node = reverse ? node->rb_right : node->rb_left;
        } else node = reverse ? node->rb_left : node->rb_right;
    }
    return best;
}

static int copy_mnt_id_req(const struct mnt_id_req __user *req, struct mnt_id_req *kreq)
{
    u32 size;
    if (get_user(size, &req->size)) return -EFAULT;
    if (size > 4096) return -E2BIG;
    if (size < MNT_ID_REQ_SIZE_VER0) return -EINVAL;
    int err = copy_struct_from_user(kreq, sizeof(*kreq), req, size);
    if (err) return err;
    if (kreq->spare || kreq->mnt_id <= MNT_UNIQUE_ID_OFFSET) return -EINVAL;
    return 0;
}

static struct mnt_namespace *grab_requested_mnt_ns(const struct mnt_id_req *req, struct path *root)
{
    struct task_struct *task = sched_current_task();
    struct mnt_namespace *own = task->nsproxy->mnt_ns, *ns;
    if (req->mnt_ns_id) ns = lookup_mnt_ns(req->mnt_ns_id);
    else {
        ns = own;
        get_mnt_ns(ns);
    }
    if (!ns) return NULL;
    if (!ns->root || (ns != own && !task_ns_capable(task, ns->user_ns, CAP_SYS_ADMIN))) {
        put_mnt_ns(ns);
        return NULL;
    }
    struct task_fs_paths *paths = sched_task_paths(task);
    if (own == ns && paths->root.mnt) *root = paths->root;
    else *root = (struct path){ &ns->root->mnt, ns->root->mnt.mnt_root };
    return ns;
}

static int request_mount(struct mnt_namespace *ns, const struct path *root,
                         u64 id, struct mount **result)
{
    struct mount *mount = find_mount_id(ns, id);
    if (!mount) return -ENOENT;
    if (!vfs_mount_under_root(mount, root) &&
        !task_ns_capable(sched_current_task(), ns->user_ns, CAP_SYS_ADMIN)) return -EPERM;
    *result = mount;
    return 0;
}

long sys_listmount(const struct mnt_id_req __user *req, u64 __user *ids,
                   size_t count, unsigned int flags)
{
    if (flags & ~LISTMOUNT_REVERSE) return -EINVAL;
    if (count > 1000000) return -EOVERFLOW;
    if (!access_ok(ids, count * sizeof(*ids))) return -EFAULT;
    struct mnt_id_req input;
    int err = copy_mnt_id_req(req, &input);
    if (err) return err;
    if (input.param && input.param <= MNT_UNIQUE_ID_OFFSET) return -EINVAL;
    struct path root;
    struct mnt_namespace *ns = grab_requested_mnt_ns(&input, &root);
    if (!ns) return -ENOENT;
    if (input.mnt_id != LSMT_ROOT) {
        struct mount *parent;
        err = request_mount(ns, &root, input.mnt_id, &parent);
        if (err) goto done;
        root = (struct path){ &parent->mnt, parent->mnt.mnt_root };
    }

    if (count > ns->nr_mounts) count = ns->nr_mounts;
    if (!count) goto done;
    u64 *buf = kmalloc_array(count, sizeof(*buf), GFP_KERNEL_ACCOUNT);
    if (!buf) {
        err = -ENOMEM;
        goto done;
    }
    bool reverse = flags & LISTMOUNT_REVERSE;
    struct rb_node *node = first_mount_after(ns, input.param, reverse);
    size_t used = 0;
    while (node && used < count) {
        struct mount *m = rb_entry(node, struct mount, mnt_node);
        if (m->mnt_id_unique != input.mnt_id && vfs_mount_under_root(m, &root))
            buf[used++] = m->mnt_id_unique;
        node = reverse ? rb_prev(node) : rb_next(node);
    }
    err = used && copy_to_user(ids, buf, used * sizeof(*buf)) ? -EFAULT : (int)used;
    kfree(buf);
done:
    put_mnt_ns(ns);
    return err;
}

static u64 mnt_to_attr_flags(const struct vfsmount *mnt)
{
    unsigned int flags = mnt->mnt_flags;
    u64 attr = 0;
    if (flags & MNT_READONLY) attr |= MOUNT_ATTR_RDONLY;
    if (flags & MNT_NOSUID) attr |= MOUNT_ATTR_NOSUID;
    if (flags & MNT_NODEV) attr |= MOUNT_ATTR_NODEV;
    if (flags & MNT_NOEXEC) attr |= MOUNT_ATTR_NOEXEC;
    if (flags & MNT_NODIRATIME) attr |= MOUNT_ATTR_NODIRATIME;
    if (flags & MNT_NOSYMFOLLOW) attr |= MOUNT_ATTR_NOSYMFOLLOW;
    if (flags & MNT_NOATIME) attr |= MOUNT_ATTR_NOATIME;
    else if (!(flags & MNT_RELATIME)) attr |= MOUNT_ATTR_STRICTATIME;
    if (mnt_idmap(mnt) != &nop_mnt_idmap) attr |= MOUNT_ATTR_IDMAP;
    return attr;
}

static u64 mnt_to_propagation_flags(struct mount *m)
{
    u64 flags = 0;
    if (IS_MNT_SHARED(m)) flags |= MS_SHARED;
    if (IS_MNT_SLAVE(m)) flags |= MS_SLAVE;
    if (IS_MNT_UNBINDABLE(m)) flags |= MS_UNBINDABLE;
    return flags ? flags : MS_PRIVATE;
}

static void statmount_basic(struct mount *m, const struct path *root, u64 mask, struct statmount *sm)
{
    struct path path = { &m->mnt, m->mnt.mnt_root };
    if (mask & STATMOUNT_SB_BASIC) {
        struct super_block *sb = m->mnt.mnt_sb;
        if (!sb->s_magic) {
            struct kstatfs fs;
            vfs_path_statfs(&path, &fs);
        }
        sm->sb_magic = sb->s_magic;
        sm->sb_dev_major = MAJOR(sb->s_dev);
        sm->sb_dev_minor = MINOR(sb->s_dev);
        sm->sb_flags = sb->s_flags & (SB_RDONLY | SB_SYNCHRONOUS | SB_DIRSYNC | SB_LAZYTIME);
        sm->mask |= STATMOUNT_SB_BASIC;
    }
    if (mask & STATMOUNT_MNT_BASIC) {
        struct mount *parent = m->point.mnt ? real_mount(m->point.mnt) : m;
        sm->mnt_id = m->mnt_id_unique;
        sm->mnt_id_old = m->mnt_id;
        sm->mnt_parent_id = parent->mnt_id_unique;
        sm->mnt_parent_id_old = parent->mnt_id;
        sm->mnt_attr = mnt_to_attr_flags(&m->mnt);
        sm->mnt_propagation = mnt_to_propagation_flags(m);
        sm->mnt_peer_group = m->mnt_group_id;
        sm->mnt_master = m->mnt_master ? m->mnt_master->mnt_group_id : 0;
        sm->mask |= STATMOUNT_MNT_BASIC;
    }
    if (mask & STATMOUNT_PROPAGATE_FROM) {
        if (m->mnt_master) sm->propagate_from = vfs_mount_dominating_group(m, root);
        sm->mask |= STATMOUNT_PROPAGATE_FROM;
    }
    if (mask & STATMOUNT_MNT_NS_ID) {
        sm->mnt_ns_id = m->mnt_ns->seq;
        sm->mask |= STATMOUNT_MNT_NS_ID;
    }
}

static int statmount_strings(struct mount *m, const struct path *root, u64 mask,
                             struct statmount *sm, size_t capacity)
{
    struct path path = { &m->mnt, m->mnt.mnt_root };
    static const u32 fields[] = {
        STATMOUNT_FS_TYPE, STATMOUNT_MNT_ROOT, STATMOUNT_MNT_POINT, STATMOUNT_MNT_OPTS,
    };
    size_t pos = 0;
    for (unsigned int i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        if (!(mask & fields[i])) continue;
        if (sizeof(*sm) + pos >= capacity) return -EOVERFLOW;
        char *str = sm->str + pos;
        size_t room = capacity - sizeof(*sm) - pos;
        int err = 0;
        switch (fields[i]) {
        case STATMOUNT_FS_TYPE:
            sm->fs_type = pos;
            if (strscpy(str, m->filesystem ? m->filesystem : "none", room) < 0) return -EOVERFLOW;
            break;
        case STATMOUNT_MNT_ROOT:
            sm->mnt_root = pos;
            err = vfs_mount_root_name(m->mnt_ns, &path, str, room);
            break;
        case STATMOUNT_MNT_POINT:
            sm->mnt_point = pos;
            err = vfs_path_format(m->mnt_ns, root, &path, str, room);
            if (err == -ENOENT) {
                str[0] = 0;
                err = 0;
            }
            break;
        case STATMOUNT_MNT_OPTS: {
            sm->mnt_opts = pos;
            const struct super_operations *ops = m->mnt.mnt_sb->s_op;
            if (!ops || !ops->show_options) break;
            struct seq_file seq = { .buf = str, .size = room };
            err = ops->show_options(&seq, path.dentry);
            if (seq_has_overflowed(&seq)) return -EOVERFLOW;
            str[seq.count] = 0;
            if (str[0] == ',') memmove(str, str + 1, seq.count);
            break;
        }
        }
        if (err) return err == -ENAMETOOLONG || err == -ERANGE ? -EOVERFLOW : err;
        sm->mask |= fields[i];
        pos += strlen(str) + 1;
    }
    sm->size = (capacity < sizeof(*sm) ? capacity : sizeof(*sm)) + pos;
    return 0;
}

long sys_statmount(const struct mnt_id_req __user *req, struct statmount __user *buf,
                   size_t size, unsigned int flags)
{
    if (flags) return -EINVAL;
    struct mnt_id_req input;
    int err = copy_mnt_id_req(req, &input);
    if (err) return err;
    struct path root;
    struct mnt_namespace *ns = grab_requested_mnt_ns(&input, &root);
    if (!ns) return -ENOENT;
    if (!access_ok(buf, size)) {
        err = -EFAULT;
        goto out;
    }
    const u64 strings = STATMOUNT_FS_TYPE | STATMOUNT_MNT_ROOT |
                        STATMOUNT_MNT_POINT | STATMOUNT_MNT_OPTS;
    if (size == sizeof(*buf) && (input.param & strings)) {
        err = -EOVERFLOW;
        goto out;
    }
    struct mount *mount;
    err = request_mount(ns, &root, input.mnt_id, &mount);
    if (err) goto out;
    size_t alloc = sizeof(*buf);
    if (input.param & strings) alloc += 4 * VFS_PATH_MAX;
    struct statmount *sm = kzalloc(alloc, GFP_KERNEL_ACCOUNT);
    if (!sm) {
        err = -ENOMEM;
        goto out;
    }
    statmount_basic(mount, &root, input.param, sm);
    err = statmount_strings(mount, &root, input.param, sm, size < alloc ? size : alloc);
    if (!err && sm->size && copy_to_user(buf, sm, sm->size)) err = -EFAULT;
    kfree(sm);
out:
    put_mnt_ns(ns);
    return err;
}

#define TREE_LOOKUP_FLAGS (AT_EMPTY_PATH | AT_RECURSIVE | AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT)

static int lookup_mount_path(struct mnt_namespace *ns, struct task_struct *task, int dfd,
                             unsigned long pathname, unsigned int flags, struct vfs_lookup_result *result)
{
    return resolve_user_object_at_flags(ns, task, dfd, pathname, flags & AT_EMPTY_PATH,
            false, flags & AT_SYMLINK_NOFOLLOW ? 0 : VFS_LOOKUP_FOLLOW, result);
}

/** @brief Return an O_PATH descriptor, cloning into an anonymous namespace on request. */
int open_tree(struct mnt_namespace *ns, struct task_struct *task, int dfd,
              unsigned long pathname, unsigned int flags)
{
    if (flags & ~(TREE_LOOKUP_FLAGS | OPEN_TREE_CLOEXEC | OPEN_TREE_CLONE)) return -EINVAL;
    bool clone = flags & OPEN_TREE_CLONE;
    if ((flags & AT_RECURSIVE) && !clone) return -EINVAL;
    if (!ns) return -ENOENT;
    if (clone && !task_ns_capable(task, ns->user_ns, CAP_SYS_ADMIN)) return -EPERM;
    struct vfs_lookup_result found = {0};
    int fd = lookup_mount_path(ns, task, dfd, pathname, flags, &found);
    if (fd) return fd;
    fd = get_unused_fd_flags(flags & OPEN_TREE_CLOEXEC);
    if (fd >= 0) {
        struct file *file = clone ? open_detached_copy(&found.path, flags & AT_RECURSIVE) :
                                    dentry_open(&found.path, O_PATH, current_cred());
        if (IS_ERR(file)) {
            put_unused_fd(fd);
            fd = PTR_ERR(file);
        } else fd_install(fd, file);
    }
    vfs_path_put(&found.path);
    return fd;
}

/** @brief Convert mount attributes to the distinct per-attachment MNT_* encoding. */
int mount_attr_flags(unsigned long long attr, bool set_atime)
{
    const u64 mask = MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV |
                     MOUNT_ATTR_NOEXEC | MOUNT_ATTR_NOSYMFOLLOW | MOUNT_ATTR_NODIRATIME |
                     MOUNT_ATTR__ATIME;
    if (attr & ~mask) return -EINVAL;
    int flags = 0;
    if (attr & MOUNT_ATTR_RDONLY) flags |= MNT_READONLY;
    if (attr & MOUNT_ATTR_NOSUID) flags |= MNT_NOSUID;
    if (attr & MOUNT_ATTR_NODEV) flags |= MNT_NODEV;
    if (attr & MOUNT_ATTR_NOEXEC) flags |= MNT_NOEXEC;
    if (attr & MOUNT_ATTR_NOSYMFOLLOW) flags |= MNT_NOSYMFOLLOW;
    if (attr & MOUNT_ATTR_NODIRATIME) flags |= MNT_NODIRATIME;
    if (set_atime) {
        switch (attr & MOUNT_ATTR__ATIME) {
        case MOUNT_ATTR_RELATIME: flags |= MNT_RELATIME; break;
        case MOUNT_ATTR_NOATIME: flags |= MNT_NOATIME; break;
        case MOUNT_ATTR_STRICTATIME: break;
        default: return -EINVAL;
        }
    }
    return flags;
}

struct mount_kattr {
    unsigned int attr_set, attr_clr;
    u64 propagation;
    bool recurse;
    struct user_namespace *mnt_userns;
    struct mnt_idmap *mnt_idmap;
};

static int build_mount_kattr(struct task_struct *task, const struct mount_attr *attr,
                             struct mount_kattr *kattr)
{
    u64 prop = attr->propagation;
    if ((prop & ~(MS_SHARED | MS_PRIVATE | MS_SLAVE | MS_UNBINDABLE)) || (prop & (prop - 1)))
        return -EINVAL;
    kattr->propagation = prop;
    u64 atime = attr->attr_clr & MOUNT_ATTR__ATIME;
    if (atime ? atime != MOUNT_ATTR__ATIME : (attr->attr_set & MOUNT_ATTR__ATIME) != 0)
        return -EINVAL;
    int set = mount_attr_flags(attr->attr_set & ~(u64)MOUNT_ATTR_IDMAP, atime != 0);
    int clr = mount_attr_flags(attr->attr_clr, false);
    if (set < 0 || clr < 0) return -EINVAL;
    kattr->attr_set = set;
    kattr->attr_clr = clr | (atime ? MNT_RELATIME | MNT_NOATIME : 0);
    if (!(attr->attr_set & MOUNT_ATTR_IDMAP)) return 0;
    if (attr->userns_fd > __INT_MAX__) return -EINVAL;

    struct fd fd = fdget(attr->userns_fd);
    if (fd_empty(fd)) return -EBADF;
    int err = -EINVAL;
    if (proc_ns_file(fd_file(fd))) {
        struct ns_common *ns = get_proc_ns(file_inode(fd_file(fd)));
        if (ns->ops->type == CLONE_NEWUSER) {
            struct user_namespace *user_ns = container_of(ns, struct user_namespace, ns);
            err = -EPERM;
            if (user_ns != &init_user_ns && task_ns_capable(task, user_ns, CAP_SYS_ADMIN)) {
                kattr->mnt_userns = get_user_ns(user_ns);
                err = 0;
            }
        }
    }
    fdput(fd);
    return err;
}

static int can_idmap_mount(struct task_struct *task, const struct mount_kattr *kattr,
                           struct mount *m)
{
    struct super_block *sb = m->mnt.mnt_sb;
    if (!kattr->mnt_idmap) return 0;
    if (sb->s_user_ns == kattr->mnt_userns) return -EINVAL;
    if (mnt_idmap(&m->mnt) != &nop_mnt_idmap) return -EPERM;
    if (!sb->s_type || !(sb->s_type->fs_flags & FS_ALLOW_IDMAP) || (sb->s_iflags & SB_I_NOIDMAP))
        return -EINVAL;
    struct user_namespace *owner = sb->s_user_ns == &init_user_ns ? NULL : sb->s_user_ns;
    if (!task_ns_capable(task, owner, CAP_SYS_ADMIN)) return -EPERM;
    return is_anon_ns(m->mnt_ns) ? 0 : -EINVAL;
}

static bool mount_in_range(struct mount *m, const struct path *root, bool recurse)
{
    return &m->mnt == root->mnt || (recurse && vfs_mount_under_root(m, root));
}

static int do_mount_setattr(struct mnt_namespace *ns, struct task_struct *task,
                            struct path *path, struct mount_kattr *kattr)
{
    if (!vfs_path_is_mount_root(path)) return -EINVAL;
    struct mount *root = real_mount(path->mnt);
    struct mnt_namespace *owner = root->mnt_ns;
    if (owner != ns && !(is_anon_ns(owner) && root == owner->root)) return -EINVAL;
    if (kattr->mnt_userns) {
        struct mnt_idmap *map = alloc_mnt_idmap(kattr->mnt_userns);
        if (IS_ERR(map)) return PTR_ERR(map);
        kattr->mnt_idmap = map;
    }
    /* The mount graph is serialized by the caller. Finish all fallible work
     * before publishing any new attribute or mapping on the selected mounts. */
    for (struct mount *m = owner->mount_list; m; m = m->next) {
        if (!mount_in_range(m, path, kattr->recurse)) continue;
        unsigned int next = (m->mnt.mnt_flags & ~kattr->attr_clr) | kattr->attr_set;
        if (!can_change_locked_flags(m, next)) return -EPERM;
        int err = can_idmap_mount(task, kattr, m);
        if (err) return err;
        if (m->writers && (kattr->mnt_idmap ||
            ((next & MNT_READONLY) && !(m->mnt.mnt_flags & MNT_READONLY)))) return -EBUSY;
    }
    if (kattr->propagation) {
        int rc = vfs_mount_set_propagation(owner, path, kattr->propagation |
                                           (kattr->recurse ? MS_REC : 0));
        if (rc) return rc;
    }
    for (struct mount *m = owner->mount_list; m; m = m->next) {
        if (!mount_in_range(m, path, kattr->recurse)) continue;
        m->mnt.mnt_flags = (m->mnt.mnt_flags & ~kattr->attr_clr) | kattr->attr_set;
        if (kattr->mnt_idmap)
            m->mnt.mnt_idmap = mnt_idmap_get(kattr->mnt_idmap);
    }
    if (!kattr->propagation) vfs_namespace_changed(owner);
    return 0;
}

/** @brief Change policy on one mount or a subtree, including detached idmapped mounts. */
int mount_setattr(struct mnt_namespace *ns, struct task_struct *task, int dfd,
                  unsigned long pathname, unsigned int flags, unsigned long uattr, size_t usize)
{
    if (flags & ~TREE_LOOKUP_FLAGS) return -EINVAL;
    if (usize > PAGE_SIZE) return -E2BIG;
    if (usize < MOUNT_ATTR_SIZE_VER0) return -EINVAL;
    if (!ns || !task_ns_capable(task, ns->user_ns, CAP_SYS_ADMIN)) return -EPERM;
    struct mount_attr attr;
    int err = copy_struct_from_user(&attr, sizeof(attr), (const void __user *)uattr, usize);
    if (err || !(attr.attr_set | attr.attr_clr | attr.propagation)) return err;
    struct mount_kattr kattr = { .recurse = !!(flags & AT_RECURSIVE) };
    err = build_mount_kattr(task, &attr, &kattr);
    if (err) return err;
    struct vfs_lookup_result found = {0};
    err = lookup_mount_path(ns, task, dfd, pathname, flags, &found);
    if (!err) {
        err = do_mount_setattr(ns, task, &found.path, &kattr);
        vfs_path_put(&found.path);
    }
    if (kattr.mnt_idmap) mnt_idmap_put(kattr.mnt_idmap);
    put_user_ns(kattr.mnt_userns);
    return err;
}

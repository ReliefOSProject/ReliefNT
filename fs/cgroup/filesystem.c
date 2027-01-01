/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/fsnotify.h>
#include <reliefnt/futex.h>
#include <reliefnt/heap.h>
#include <reliefnt/mount.h>
#include <reliefnt/permissions.h>
#include <reliefnt/proc_stats.h>
#include <reliefnt/pid_namespace.h>
#include <reliefnt/sched.h>
#include <reliefnt/text_stream.h>
#include <reliefnt/wait.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/poll.h>
#include <linux/statfs.h>

#define CGROUP_FILE_SHIFT 5u
#define CGROUP_COMMAND_MAX 4095u
_Static_assert(CG_FILE_COUNT <= (1u << CGROUP_FILE_SHIFT), "cgroup inode file bits");

/* Exact control-inode metadata survives dentry churn and controller retirement
 * while pinned. Unmodified, unpinned controls can use their creation defaults. */
struct cgroup_control_metadata {
    struct cgroup_control_metadata *next;
    struct cgroup *group;
    uint64_t key;
    uint32_t pins;
    bool changed;
    struct reliefos_permissions mode;
};

struct cgroup_control_open {
    struct fs_access_cred cred;
    struct cgroup_namespace *ns;
    uint64_t events_seen;
};

bool cgroup_nsdelegate;

bool cgroup2_namespace_delegation_enabled(void)
{
    return cgroup_nsdelegate;
}

static struct cgroup_namespace *cgroup_current_namespace(void)
{
    const struct task *caller = sched_current_task();
    return caller ? caller->cgroup_ns : NULL;
}

static const struct vfs_backend_ops cgroup_ops;
static const struct cgroup_control {
    const char *name;
    bool writable;
} controls[CG_FILE_COUNT] = {
    [CG_PROCS] = {"cgroup.procs", true}, [CG_THREADS] = {"cgroup.threads", false},
    [CG_CONTROLLERS] = {"cgroup.controllers", false}, [CG_SUBTREE] = {"cgroup.subtree_control", true},
    [CG_TYPE] = {"cgroup.type", false}, [CG_EVENTS] = {"cgroup.events", false},
    [CG_STAT] = {"cgroup.stat", false}, [CG_KILL] = {"cgroup.kill", true},
    [CG_CPU_STAT] = {"cpu.stat", false},
    [CG_CPU_MAX] = {"cpu.max", true},
    [CG_CPU_WEIGHT] = {"cpu.weight", true}, [CG_CPU_WEIGHT_NICE] = {"cpu.weight.nice", true},
    [CG_MEMORY_CURRENT] = {"memory.current", false}, [CG_MEMORY_STAT] = {"memory.stat", false},
    [CG_MEMORY_HIGH] = {"memory.high", true}, [CG_MEMORY_MAX] = {"memory.max", true},
    [CG_MEMORY_EVENTS] = {"memory.events", false},
    [CG_MEMORY_EVENTS_LOCAL] = {"memory.events.local", false},
    [CG_MEMORY_SWAP_CURRENT] = {"memory.swap.current", false},
    [CG_MEMORY_SWAP_MAX] = {"memory.swap.max", true},
    [CG_MEMORY_SWAP_EVENTS] = {"memory.swap.events", false},
    [CG_PIDS_MAX] = {"pids.max", true},
    [CG_PIDS_CURRENT] = {"pids.current", false}, [CG_PIDS_PEAK] = {"pids.peak", false},
    [CG_PIDS_EVENTS] = {"pids.events", false}, [CG_PIDS_LOCAL] = {"pids.events.local", false},
    [CG_FREEZE] = {"cgroup.freeze", true},
};

static uint32_t control_epoch(const struct cgroup *group, enum cgroup_file file)
{
    if (file >= CG_CPU_MAX && file <= CG_CPU_WEIGHT_NICE) return group->cpu_epoch;
    if (file >= CG_MEMORY_CURRENT && file <= CG_MEMORY_SWAP_EVENTS) return group->memory_epoch;
    if (file >= CG_PIDS_MAX && file <= CG_PIDS_LOCAL) return group->pids_epoch;
    return 0;
}

static uint32_t file_controller(enum cgroup_file file)
{
    if (file >= CG_CPU_MAX && file <= CG_CPU_WEIGHT_NICE) return CGROUP_CTL_CPU;
    if (file >= CG_MEMORY_CURRENT && file <= CG_MEMORY_SWAP_EVENTS) return CGROUP_CTL_MEMORY;
    if (file >= CG_PIDS_MAX && file <= CG_PIDS_LOCAL) return CGROUP_CTL_PIDS;
    return 0;
}

/** @brief Encode group, file and controller incarnation into a stable inode key. */
struct storage_node cgroup_node(const struct cgroup *g, enum cgroup_file file, uint32_t epoch)
{
    return (struct storage_node){.type = file == CG_DIR ? RELIEFOS_FS_TYPE_DIR : RELIEFOS_FS_TYPE_FILE,
        .flags = STORAGE_NODE_FLAG_CGROUP, .first_cluster = g->id,
        .entry_id = ((uint64_t)g->id << 32) |
            (file_controller(file) ? (uint64_t)epoch << CGROUP_FILE_SHIFT : 0) | file};
}

/** @brief Publish an event on the shared hierarchy, or retire an unlinked inode's watch. */
void cgroup_notify(const struct storage_node *node, bool removed)
{
    struct fsnotify_key key = {.ops = &cgroup_ops, .context = &cgroup_root, .node = *node};
    if (removed) fsnotify_delete(&key);
    else fsnotify_emit(&key, IN_MODIFY, 0, NULL, false);
}

/** @brief Map a canonical inode number to its file selector. */
static enum cgroup_file node_file(const struct storage_node *node)
{ return node->entry_id & ((1u << CGROUP_FILE_SHIFT) - 1u); }

/** @brief Test visibility under execution ownership (remote exits do not change it). */
static bool file_visible(const struct cgroup *g, enum cgroup_file file)
{
    if (!g->linked || file >= CG_FILE_COUNT) return false;
#ifndef CONFIG_SWAP
    if (file >= CG_MEMORY_SWAP_CURRENT && file <= CG_MEMORY_SWAP_EVENTS) return false;
#endif
    uint32_t controller = file_controller(file);
    if (controller == CGROUP_CTL_CPU) return g->parent && cgroup_cpu_enabled(g);
    if (controller == CGROUP_CTL_MEMORY) return g->parent ? cgroup_memory_enabled(g) : file == CG_MEMORY_STAT;
    if (controller == CGROUP_CTL_PIDS) return cgroup_pids_enabled(g);
    return g->parent || (file != CG_TYPE && file != CG_EVENTS && file != CG_KILL && file != CG_FREEZE);
}

/** @brief Match a visible inode, never a recreated directory or controller generation. */
static bool node_live(const struct cgroup *g, const struct storage_node *node)
{
    enum cgroup_file file = node_file(node);
    return g && file_visible(g, file) &&
        node->entry_id == cgroup_node(g, file, control_epoch(g, file)).entry_id;
}

/** @brief Look up one live directory or control file with no text-path replay. */
static int cgroup_lookup(void *context, const struct storage_node *parent, const char *name,
                         struct storage_node *out)
{
    (void)context;
    struct cgroup *g = cgroup_find(parent->first_cluster);
    if (!node_live(g, parent)) return -ENOENT;
    if (node_file(parent) != CG_DIR) return -ENOTDIR;
    for (enum cgroup_file file = CG_PROCS; file < CG_FILE_COUNT; ++file) {
        if (!file_visible(g, file) || __builtin_strcmp(controls[file].name, name)) continue;
        *out = cgroup_node(g, file, control_epoch(g, file));
        return 0;
    }
    for (struct cgroup *child = g->children; child; child = child->sibling) {
        if (__builtin_strcmp(child->name, name)) continue;
        *out = cgroup_node(child, CG_DIR, 0);
        return 0;
    }
    return -ENOENT;
}

/** @brief Find the shared metadata slot of an exact control incarnation.
 * @param group Live group under execution ownership.
 * @param key Immutable cgroup inode key. @return Borrowed list slot.
 */
static struct cgroup_control_metadata **cgroup_metadata_slot(struct cgroup *group, uint64_t key)
{
    struct cgroup_control_metadata **slot = &group->metadata;
    while (*slot && (*slot)->key != key) slot = &(*slot)->next;
    return slot;
}

/** @brief Compute an unmodified control's original metadata.
 * @param group Borrowed live group. @param file Live control selector.
 * @return Default mode and publication-time owner, not directory ownership.
 */
static struct reliefos_permissions cgroup_control_default(const struct cgroup *group,
                                                          enum cgroup_file file)
{
    bool controller = file_controller(file) != 0;
    uint32_t mode=file == CG_KILL ? 0200u : controls[file].writable ? 0644u : 0444u;
    return (struct reliefos_permissions){mode,
        controller ? group->pids_uid : group->control_uid,
        controller ? group->pids_gid : group->control_gid};
}

/** @brief Pin the group and, for controls, shared exact-inode metadata. */
static int cgroup_retain(void *context, const struct storage_node *node, void **pin)
{
    (void)context;
    *pin = NULL;
    struct cgroup *g = cgroup_find(node->first_cluster);
    if (!node_live(g, node)) return -ENOENT;
    enum cgroup_file file = node_file(node);
    if (file == CG_DIR) *pin = g;
    else {
        struct cgroup_control_metadata **slot = cgroup_metadata_slot(g, node->entry_id);
        if (!*slot) {
            struct cgroup_control_metadata *meta = kernel_malloc(sizeof(*meta));
            if (!meta) return -ENOMEM;
            *meta = (struct cgroup_control_metadata){.group=g,.key=node->entry_id,
                .mode=cgroup_control_default(g, file)};
            *slot = meta;
        }
        ++(*slot)->pins;
        *pin = *slot;
    }
    uint64_t flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    cgroup_get_locked(g);
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
    return 0;
}

/** @brief Free metadata once neither a live override nor an inode pin needs it.
 * @param group Owning group under execution ownership. @param node Exact key.
 * @param meta Borrowed record, whose storage may be freed before return.
 */
static void cgroup_metadata_drop(struct cgroup *group, const struct storage_node *node,
                                  struct cgroup_control_metadata *meta)
{
    if (meta->pins || (meta->changed && node_live(group, node))) return;
    struct cgroup_control_metadata **slot = cgroup_metadata_slot(group, meta->key);
    *slot = meta->next;
    kernel_free(meta);
}

/** @brief Release the inode and metadata pins independent of the live name. */
static void cgroup_release(void *context, const struct storage_node *node, void *pin)
{
    (void)context;
    struct cgroup *group = pin;
    if (node_file(node) != CG_DIR) {
        struct cgroup_control_metadata *meta = pin;
        group = meta->group;
        --meta->pins;
        cgroup_metadata_drop(group, node, meta);
    }
    uint64_t flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    cgroup_put_locked(group);
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
    cgroup2_kick();
}

/** @brief Compare immutable keys; watches also use this after namespace removal. */
static bool cgroup_same(void *context, const struct storage_node *a, const struct storage_node *b)
{ (void)context; return a->entry_id == b->entry_id; }

/** @brief Borrow current filesystem credentials, treating kernel I/O as trusted.
 * @return A snapshot valid under current execution ownership, with borrowed groups.
 */
static struct fs_access_cred cgroup_caller_cred(void)
{
    const struct task *task = sched_current_task();
    return fs_access_credentials(task && task->kind != TASK_KIND_KERNEL ? task : NULL, false);
}

/** @brief Return directory or control metadata for a retained inode key. */
static struct reliefos_permissions cgroup_mode(struct cgroup *group, const struct storage_node *node)
{
    enum cgroup_file file = node_file(node);
    if (file == CG_DIR) return group->mode;
    struct cgroup_control_metadata *meta = *cgroup_metadata_slot(group, node->entry_id);
    return meta ? meta->mode : cgroup_control_default(group, file);
}

/** @copydoc cgroup_procs_may_write */
int cgroup_procs_may_write(struct cgroup *group, const struct fs_access_cred *cred)
{
    struct storage_node procs = cgroup_node(group, CG_PROCS, 0);
    struct reliefos_permissions mode = cgroup_mode(group, &procs);
    return fs_permissions_check_mode(cred, false, &mode, FS_ACCESS_WRITE);
}

/** @brief Authorize a supported control mutation using its exact inode DAC.
 * @param group Live inode owner. @param node Its live inode key.
 * @param cred Borrowed credentials from the opening or path operation.
 * @return Zero or negative DAC/unsupported-operation errno.
 */
static int cgroup_control_access(struct cgroup *group, const struct storage_node *node,
                                 const struct fs_access_cred *cred)
{
    enum cgroup_file file = node_file(node);
    if (!controls[file].writable) return -EPERM;
    struct reliefos_permissions mode = cgroup_mode(group, node);
    return fs_permissions_check_mode(cred, false, &mode, FS_ACCESS_WRITE);
}

/** @brief Read or persist the exact live inode's VFS-authorized DAC metadata.
 * @param context Shared hierarchy context. @param path Pinned directory or control.
 * @param value Receives metadata, or supplies the already authorized change.
 * @param write True to update metadata. @return Zero, ENODEV or EROFS.
 * Directory updates never affect control inodes, and changing a control's
 * attributes does not change its supported operations.
 */
static int cgroup_permissions(void *context, const struct vfs_path *path,
                              struct reliefos_permissions *value, bool write)
{
    (void)context;
    const struct storage_node *node = vfs_path_node(path);
    struct cgroup *g = cgroup_find(node->first_cluster);
    if (!node_live(g, node)) return -ENODEV;
    enum cgroup_file file = node_file(node);
    if (!write) { *value = cgroup_mode(g, node); return 0; }
    if (vfs_path_mount_flags(path) & MS_RDONLY) return -EROFS;
    struct reliefos_permissions mode = {value->mode & 07777u, value->uid, value->gid};
    if (file == CG_DIR) g->mode = mode;
    else {
        /* A retained path has already materialized the exact inode record. */
        struct cgroup_control_metadata *meta = *cgroup_metadata_slot(g, node->entry_id);
        if (!meta) return -ENODEV;
        meta->mode = mode;
        meta->changed = true;
    }
    return 0;
}

/** @brief Report shared device identity and zero links for retired inode incarnations. */
static int cgroup_stat(void *context, const struct vfs_path *path, struct linux_stat_abi *out)
{
    (void)context;
    const struct storage_node *node = vfs_path_node(path);
    struct cgroup *g = cgroup_find(node->first_cluster);
    enum cgroup_file file = node_file(node);
    if (!g || file >= CG_FILE_COUNT) return -ENOENT;
    struct reliefos_permissions mode = cgroup_mode(g, node);
    uint64_t links = 0;
    if (node_live(g, node)) {
        links = file == CG_DIR ? 2 : 1;
        if (file == CG_DIR) for (const struct cgroup *child = g->children; child; child = child->sibling) ++links;
    }
    *out = (struct linux_stat_abi){.st_dev = CGROUP_DEVICE, .st_ino = node->entry_id, .st_nlink = links,
        .st_mode = (file == CG_DIR ? LINUX_S_IFDIR : LINUX_S_IFREG) | mode.mode,
        .st_uid = mode.uid, .st_gid = mode.gid, .st_blksize = 4096};
    return 0;
}

/** @brief Return Linux cgroup2 magic and the shared device's filesystem ID. */
static int cgroup_statfs(void *context, const struct storage_node *node, struct linux_statfs_abi *out)
{
    (void)context; (void)node;
    *out = (struct linux_statfs_abi){.f_type = CGROUP_MAGIC, .f_bsize = 4096, .f_frsize = 4096,
        .f_namelen = VFS_NAME_MAX, .f_fsid = {CGROUP_DEVICE, 0}};
    return 0;
}

/** @brief Publish a child only with write/search DAC on the actual parent.
 * @param context Borrowed cgroup filesystem context. @param parent Retained directory.
 * @param name Literal component. @param type Requested Linux inode type.
 * @param mode Borrowed creation metadata. @param target Unused symlink target.
 * @param umask Process creation mask. @param out Receives the new node.
 * @param pin Optional owned backing reference. @return Zero or negative errno.
 * The backend enforces parent DAC even for internal callers without a
 * pathname permission walk, and reserves disabled control names.
 */
static int cgroup_create(void *context, const struct storage_node *parent, const char *name, uint32_t type,
                         const struct reliefos_permissions *mode, const char *target, uint32_t umask,
                         struct storage_node *out, void **pin)
{
    (void)context; (void)target;
    if (type != LINUX_S_IFDIR) return -EPERM;
    struct cgroup *group = cgroup_find(parent->first_cluster);
    if (!node_live(group, parent)) return -ENOENT;
    if (node_file(parent) != CG_DIR) return -ENOTDIR;
    struct fs_access_cred cred = cgroup_caller_cred();
    int rc = fs_permissions_check_mode(&cred, true, &group->mode, FS_ACCESS_WRITE | FS_ACCESS_EXEC);
    if (rc) return rc;
    for (enum cgroup_file file = CG_PROCS; file < CG_FILE_COUNT; ++file)
        if (!__builtin_strcmp(controls[file].name, name)) return -EEXIST;
    struct cgroup *g = NULL;
    struct reliefos_permissions masked = *mode;
    masked.mode &= ~umask;
    rc = cgroup_mkdir(group, name, &masked, &g);
    if (rc) return rc;
    *out = cgroup_node(g, CG_DIR, 0);
    return pin ? cgroup_retain(context, out, pin) : 0;
}

/** @brief Retire watches and unpinned metadata for removed control incarnations.
 * @param g Owning group. @param first First retired selector.
 * @param epoch Controller generation at removal, before re-publication.
 */
static void cgroup_remove_files(struct cgroup *g, enum cgroup_file first, enum cgroup_file last,
                               uint32_t epoch)
{
    bool watches = fsnotify_has_watches();
    for (enum cgroup_file file = first; file <= last; ++file) {
        struct storage_node key = cgroup_node(g, file, epoch);
        struct cgroup_control_metadata *meta = *cgroup_metadata_slot(g, key.entry_id);
        if (meta) cgroup_metadata_drop(g, &key, meta);
        if (watches) cgroup_notify(&key, true);
    }
}

/** @brief Remove an empty child after actual parent DAC and sticky checks.
 * A retained child or mount alias is not by itself permission to unlink it.
 */
static int cgroup_remove(void *context, const struct vfs_path *path, bool directory)
{
    (void)context;
    if (!directory) return -EPERM;
    const struct storage_node *node = vfs_path_node(path);
    struct cgroup *g = cgroup_find(node->first_cluster);
    if (!node_live(g, node)) return -ENOENT;
    if (node_file(node) != CG_DIR) return -ENOTDIR;
    if (!g->parent) return -EBUSY;
    struct fs_access_cred cred = cgroup_caller_cred();
    const struct reliefos_permissions *parent = &g->parent->mode;
    int rc = fs_permissions_check_mode(&cred, true, parent, FS_ACCESS_WRITE | FS_ACCESS_EXEC);
    if (rc) return rc;
    if ((parent->mode & 01000u) && cred.uid != parent->uid && cred.uid != g->mode.uid &&
        !(cred.caps & (1ULL << CAP_FOWNER))) return -EPERM;
    rc = cgroup_rmdir(g);
    if (!rc) {
        cgroup_remove_files(g, CG_DIR, CG_KILL, 0);
        cgroup_remove_files(g, CG_FREEZE, CG_FREEZE, 0);
        kernel_poll_readiness_notify();
        cgroup_remove_files(g, CG_CPU_MAX, CG_CPU_MAX, g->cpu_epoch);
        cgroup_remove_files(g, CG_MEMORY_CURRENT, CG_MEMORY_SWAP_EVENTS, g->memory_epoch);
        cgroup_remove_files(g, CG_PIDS_MAX, CG_PIDS_LOCAL, g->pids_epoch);
    }
    return rc;
}

/** @brief Enumerate dot entries, visible files and subgroups with monotonic directory cookies. */
static int cgroup_dir_next(const struct storage_node *node, uint64_t *cursor,
                           char *name, size_t capacity, uint32_t *type)
{
    struct cgroup *g = cgroup_find(node->first_cluster);
    if (!node_live(g, node)) return -ENOENT;
    uint64_t next = *cursor;
    const char *text = NULL;
    *type = RELIEFOS_FS_TYPE_DIR;
    if (next < 2) text = next++ ? ".." : ".";
    else {
        while (next < CG_FILE_COUNT + 1u) {
            enum cgroup_file file = (enum cgroup_file)(next++ - 1);
            if (!file_visible(g, file)) continue;
            text = controls[file].name;
            *type = RELIEFOS_FS_TYPE_FILE;
            break;
        }
        if (!text) {
            const struct cgroup *first = NULL;
            for (const struct cgroup *child = g->children; child; child = child->sibling)
                if ((uint64_t)child->id + CG_FILE_COUNT >= next && (!first || child->id < first->id)) first = child;
            if (!first) return 0;
            text = first->name;
            next = (uint64_t)first->id + CG_FILE_COUNT + 1u;
        }
    }
    size_t length = __builtin_strlen(text) + 1u;
    if (length > capacity) return -ENAMETOOLONG;
    __builtin_memcpy(name, text, length);
    *cursor = next;
    return 1;
}

/** @brief Export the legacy directory record without truncating its identity. */
static int cgroup_readdir(void *context, const struct storage_node *node, uint64_t *cursor,
                          struct reliefos_dir_entry *entry, uint64_t flags)
{
    (void)context; (void)flags;
    return cgroup_dir_next(node, cursor, entry->name, sizeof(entry->name), &entry->type);
}

/** @brief Export a Linux getdents name up to NAME_MAX. */
static int cgroup_readdir_name(void *context, const struct storage_node *node, uint64_t *cursor,
                               char *name, size_t capacity, uint64_t flags)
{
    (void)context; (void)flags;
    uint32_t type;
    return cgroup_dir_next(node, cursor, name, capacity, &type);
}

/** @brief Partition integer IDs in place by descending bit without allocating a second list. */
static void sort_ids(uint32_t *ids, size_t count, uint32_t bit)
{
    if (count < 2 || !bit) return;
    size_t first = 0, last = count;
    while (first < last) {
        if (!(ids[first] & bit)) ++first;
        else {
            uint32_t temp = ids[first];
            ids[first] = ids[--last];
            ids[last] = temp;
        }
    }
    sort_ids(ids, first, bit >> 1);
    sort_ids(ids + first, count - first, bit >> 1);
}

/** @brief Match one live thread, treating an uncharged membership as the root. */
static bool cgroup_matches(const struct cgroup *g, const struct task *task)
{
    return cgroup_live_task(task) && (task->cgroup ? task->cgroup : &cgroup_root) == g;
}

/** @brief Snapshot matching live IDs under the task lock; format and deduplicate outside it. */
static int cgroup_read_members(const struct cgroup *g, bool threads, struct text_stream *text)
{
    if (!text->capacity) return 0;
    const struct task *viewer = sched_current_task();
    const struct pid_namespace *pid_ns = viewer ? viewer->pid_ns : NULL;
    uint64_t flags;
    size_t capacity = 0;
    const struct task *task;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    for (uint32_t i = 0; (task = sched_task_at(i)); ++i)
        if (cgroup_matches(g, task) && pid_namespace_task_nr(task, pid_ns)) ++capacity;
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (!capacity) return 0;
    if (capacity > SIZE_MAX / sizeof(uint32_t)) return -ENOMEM;
    uint32_t *ids = kernel_malloc(capacity * sizeof(*ids));
    if (!ids) return -ENOMEM;
    size_t count = 0;
    /* The execution writer serializes admissions and moves; a remote exit can
     * only reduce the number of live members between the count and snapshot. */
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    for (uint32_t i = 0; count < capacity; ++i) {
        const struct task *task = sched_task_at(i);
        if (!task) break;
        if (!cgroup_matches(g, task)) continue;
        uint32_t visible = threads ? pid_namespace_task_nr(task, pid_ns) :
            pid_namespace_tgid_nr(task, pid_ns);
        if (visible) ids[count++] = visible;
    }
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (!threads) sort_ids(ids, count, 1u << 31);
    for (size_t i = 0; i < count && text->written < text->capacity; ++i) {
        if (threads || !i || ids[i] != ids[i-1]) {
            text_unsigned(text, ids[i]);
            text_string(text, "\n");
        }
    }
    kernel_free(ids);
    return 0;
}

static bool cgroup_memory_events_file(enum cgroup_file file)
{
    return file == CG_MEMORY_EVENTS || file == CG_MEMORY_EVENTS_LOCAL ||
        file == CG_MEMORY_SWAP_EVENTS;
}

/* The caller holds the corresponding scheduler or memory accounting lock. */
static uint64_t cgroup_event_generation(const struct cgroup *group, enum cgroup_file file)
{
    if (file == CG_MEMORY_EVENTS) return group->memory_events_generation;
    if (file == CG_MEMORY_EVENTS_LOCAL) return group->memory_local_events_generation;
    if (file == CG_MEMORY_SWAP_EVENTS) return group->memory_swap_events_generation;
    return group->events_generation;
}

static void cgroup_memory_read(struct cgroup *group, enum cgroup_file file,
                               struct text_stream *text, uint64_t *events_seen)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&cgroup_account_lock, &flags);
    switch (file) {
    case CG_MEMORY_CURRENT: case CG_MEMORY_SWAP_CURRENT:
        text_unsigned(text, file == CG_MEMORY_CURRENT ? group->memory_current : group->memory_swap_current);
        text_string(text, "\n");
        break;
    case CG_MEMORY_STAT: {
        const uint64_t *bytes = group->memory_bytes;
        text_string(text, "anon ");
        text_unsigned(text, bytes[MEMCG_ANON]);
        text_string(text, "\nfile ");
        text_unsigned(text, bytes[MEMCG_FILE] + bytes[MEMCG_SHMEM]);
        text_string(text, "\nkernel ");
        text_unsigned(text, bytes[MEMCG_PAGETABLE] + bytes[MEMCG_KERNEL] + bytes[MEMCG_SLAB]);
        text_string(text, "\npagetables ");
        text_unsigned(text, bytes[MEMCG_PAGETABLE]);
        text_string(text, "\nshmem ");
        text_unsigned(text, bytes[MEMCG_SHMEM]);
        text_string(text, "\nslab_unreclaimable ");
        text_unsigned(text, bytes[MEMCG_SLAB]);
        text_string(text, "\nslab ");
        text_unsigned(text, bytes[MEMCG_SLAB]);
        text_string(text, "\n");
        break;
    }
    case CG_MEMORY_HIGH: case CG_MEMORY_MAX: case CG_MEMORY_SWAP_MAX: {
        uint64_t limit = file == CG_MEMORY_HIGH ? group->memory_high_bytes :
            file == CG_MEMORY_MAX ? group->memory_max_bytes : group->memory_swap_max_bytes;
        if (limit == CGROUP_PIDS_UNLIMITED) text_string(text, "max");
        else text_unsigned(text, limit);
        text_string(text, "\n");
        break;
    }
    case CG_MEMORY_EVENTS: case CG_MEMORY_EVENTS_LOCAL: {
        const uint64_t *events = file == CG_MEMORY_EVENTS ?
            group->memory_events : group->memory_local_events;
        text_string(text, "low 0\nhigh ");
        text_unsigned(text, events[MEMCG_EVENT_HIGH]);
        text_string(text, "\nmax ");
        text_unsigned(text, events[MEMCG_EVENT_MAX]);
        text_string(text, "\noom ");
        text_unsigned(text, events[MEMCG_EVENT_OOM]);
        text_string(text, "\noom_kill ");
        text_unsigned(text, events[MEMCG_EVENT_OOM_KILL]);
        text_string(text, "\noom_group_kill 0\n");
        break;
    }
    case CG_MEMORY_SWAP_EVENTS:
        text_string(text, "high 0\nmax ");
        text_unsigned(text, group->memory_swap_max_events);
        text_string(text, "\nfail ");
        text_unsigned(text, group->memory_swap_fail_events);
        text_string(text, "\n");
        break;
    default:
        break;
    }
    if (events_seen && !text->offset && text->capacity && cgroup_memory_events_file(file))
        *events_seen = cgroup_event_generation(group, file);
    kernel_spin_unlock_irqrestore(&cgroup_account_lock, flags);
}

/** @brief Render controls under scheduler_lock, settling all CPUs for cpu.stat.
 * Supports positional text slices without allocation or counter resets. */
static int cgroup_read_control(const struct storage_node *node, uint64_t offset,
                               void *buffer, uint32_t capacity, uint32_t *read,
                               uint64_t *events_seen)
{
    *read = 0;
    struct cgroup *g = cgroup_find(node->first_cluster);
    if (!node_live(g, node)) return -ENODEV;
    struct text_stream text = {.offset = offset, .buffer = buffer, .capacity = capacity};
    enum cgroup_file file = node_file(node);
    if (file == CG_PROCS || file == CG_THREADS) {
        int rc = cgroup_read_members(g, file == CG_THREADS, &text);
        *read = text.written;
        return rc;
    }
    if (file_controller(file) == CGROUP_CTL_MEMORY) {
        cgroup_memory_read(g, file, &text, events_seen);
        *read = text.written;
        return 0;
    }
    uint64_t flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    switch (file) {
    case CG_TYPE: {
        enum cgroup_domain_type type = cgroup_domain_locked(g);
        text_string(&text, type == CGROUP_DOMAIN_INVALID ? "domain invalid\n" :
                           type == CGROUP_DOMAIN_THREADED ? "domain threaded\n" : "domain\n");
        break;
    }
    case CG_CONTROLLERS: case CG_SUBTREE: {
        bool have = false;
        uint32_t available = file == CG_CONTROLLERS ?
            (g->parent ? g->parent->subtree_control : CGROUP_CTL_ALL) : g->subtree_control;
        const struct { uint32_t bit; const char *name; } names[] = {
            {CGROUP_CTL_CPU, "cpu"}, {CGROUP_CTL_MEMORY, "memory"}, {CGROUP_CTL_PIDS, "pids"},
        };
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
            if (!(available & names[i].bit)) continue;
            if (have) text_string(&text, " ");
            text_string(&text, names[i].name);
            have = true;
        }
        if (have) text_string(&text, "\n");
        break;
    }
    case CG_EVENTS:
        text_string(&text, g->live ? "populated 1\n" : "populated 0\n");
        text_string(&text, cgroup_frozen_locked(g) ? "frozen 1\n" : "frozen 0\n");
        if (events_seen && !offset && capacity) *events_seen = g->events_generation;
        break;
    case CG_FREEZE:
        text_string(&text, g->freeze_requested ? "1\n" : "0\n");
        break;
    case CG_STAT:
        text_string(&text, "nr_descendants "); text_unsigned(&text, g->descendants);
        text_string(&text, "\nnr_dying_descendants "); text_unsigned(&text, g->dying);
        text_string(&text, "\n"); break;
    case CG_CPU_STAT: {
        sched_cpu_accounting_sync_locked();
        uint64_t now = fair_now();
        cgroup_cpu_period_sync_locked(g, now);
        text_string(&text, "usage_usec ");
        text_unsigned(&text, g->cpu_system_usec > UINT64_MAX - g->cpu_user_usec ? UINT64_MAX :
                             g->cpu_user_usec + g->cpu_system_usec);
        text_string(&text, "\nuser_usec "); text_unsigned(&text, g->cpu_user_usec);
        text_string(&text, "\nsystem_usec "); text_unsigned(&text, g->cpu_system_usec);
        text_string(&text, "\n");
        if (cgroup_cpu_enabled(g)) {
            text_string(&text, "nr_periods "); text_unsigned(&text, g->cpu_nr_periods);
            text_string(&text, "\nnr_throttled "); text_unsigned(&text, g->cpu_nr_throttled);
            uint64_t throttled = g->cpu_throttled_usec;
            if (g->cpu_throttled && now > g->cpu_throttle_start_usec) {
                uint64_t active = now - g->cpu_throttle_start_usec;
                throttled = active > UINT64_MAX - throttled ? UINT64_MAX : throttled + active;
            }
            text_string(&text, "\nthrottled_usec "); text_unsigned(&text, throttled);
            text_string(&text, "\n");
        }
        break;
    }
    case CG_CPU_MAX:
        if (g->cpu_quota_usec == CGROUP_PIDS_UNLIMITED) text_string(&text, "max ");
        else { text_unsigned(&text, g->cpu_quota_usec); text_string(&text, " "); }
        text_unsigned(&text, g->cpu_period_usec); text_string(&text, "\n"); break;
    case CG_CPU_WEIGHT:
        text_unsigned(&text, (g->fair->shares * 100 + FAIR_GROUP_WEIGHT_DEFAULT / 2) /
                      FAIR_GROUP_WEIGHT_DEFAULT);
        text_string(&text, "\n"); break;
    case CG_CPU_WEIGHT_NICE: {
        int nice = -20;
        int previous = INT32_MAX;
        for (; nice <= 19; ++nice) {
            int delta = (int)eevdf_weight(nice) - (int)g->fair->shares;
            if (delta < 0) delta = -delta;
            if (delta >= previous) break;
            previous = delta;
        }
        text_signed(&text, nice - 1); text_string(&text, "\n"); break;
    }
    case CG_PIDS_MAX:
        if (g->limit == CGROUP_PIDS_UNLIMITED) text_string(&text, "max");
        else text_unsigned(&text, g->limit);
        text_string(&text, "\n"); break;
    case CG_PIDS_CURRENT: case CG_PIDS_PEAK: case CG_PIDS_EVENTS: case CG_PIDS_LOCAL:
        if (file >= CG_PIDS_EVENTS) text_string(&text, "max ");
        text_unsigned(&text, file == CG_PIDS_CURRENT ? g->charged : file == CG_PIDS_PEAK ? g->peak :
            file == CG_PIDS_EVENTS ? g->events : g->local_events);
        text_string(&text, "\n"); break;
    default: kernel_spin_unlock_irqrestore(&scheduler_lock, flags); return -EINVAL;
    }
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
    *read = text.written;
    return 0;
}

/** @brief Read a control through its retained inode without an open snapshot. */
static int cgroup_read(void *context, const struct storage_node *node, uint64_t offset,
                       void *buffer, uint32_t capacity, uint32_t *read, uint64_t mount_flags)
{
    (void)context; (void)mount_flags;
    return cgroup_read_control(node, offset, buffer, capacity, read, NULL);
}

/** @brief Recognize ASCII whitespace in a userspace control write. */
static bool command_space(char c)
{ return c == ' ' || (c >= '\t' && c <= '\r'); }

/** @brief Parse a complete unsigned base-0 integer. */
static int command_base0(const char *text, size_t length, uint64_t *out)
{
    if (length && *text == '+') { ++text; --length; }
    if (!length) return -EINVAL;
    unsigned base = 10;
    if (length > 1 && text[0] == '0') {
        if (text[1] == 'x' || text[1] == 'X') { text += 2; length -= 2; base = 16; }
        else base = 8;
    }
    if (!length) return -EINVAL;
    uint64_t value = 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = text[i];
        unsigned digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
            c >= 'A' && c <= 'F' ? c - 'A' + 10 : base;
        if (digit >= base) return -EINVAL;
        if (value > (UINT64_MAX - digit) / base) return -ERANGE;
        value = value * base + digit;
    }
    *out = value;
    return 0;
}

/** @brief Apply the existing process and pids control range rules. */
static int command_number(const char *text, size_t length, uint32_t maximum, uint32_t *out)
{
    uint64_t value;
    if (command_base0(text, length, &value) || value > maximum) return -EINVAL;
    *out = value;
    return 0;
}

/** @brief Read the Linux signed base-0 boolean used by core cgroup controls.
 * @param text Trimmed command. @param length Command length.
 * @param out Receives the parsed boolean on success.
 * @return Zero or negative Linux syntax/range errno.
 */
static int command_bool(const char *text,size_t length,bool *out)
{
    bool negative=length && *text == '-';
    if (negative) {
        ++text;
        --length;
        if (length && *text == '+') return -EINVAL;
    }
    uint64_t value;
    int rc=command_base0(text,length,&value);
    if (rc) return rc;
    if (value > (negative ? 0u : 1u)) return -ERANGE;
    *out=value != 0;
    return 0;
}

static int command_cpu_weight(const char *text, size_t length, bool nice, uint32_t *shares)
{
    bool negative = nice && length && *text == '-';
    if (negative) {
        ++text;
        --length;
        if (length && *text == '+') return -EINVAL;
    }
    uint64_t value;
    int rc = command_base0(text, length, &value);
    if (rc) return rc;
    if (nice) {
        if (value > (negative ? 20u : 19u)) return -ERANGE;
        *shares = eevdf_weight(negative ? -(int)value : (int)value);
    } else {
        if (value < 1 || value > 10000) return -ERANGE;
        *shares = (value * FAIR_GROUP_WEIGHT_DEFAULT + 50) / 100;
    }
    return 0;
}

/** @brief Validate every controller token before changing any child file or limit. */
static int command_subtree(const char *text, size_t length, uint32_t *enable, uint32_t *disable)
{
    *enable = *disable = 0;
    for (size_t i = 0; i < length;) {
        if (command_space(text[i])) { ++i; continue; }
        if (text[i] != '+' && text[i] != '-') return -EINVAL;
        bool adding = text[i++] == '+';
        size_t start = i;
        while (i < length && !command_space(text[i])) ++i;
        size_t token_length = i - start;
        uint32_t bit = token_length == 3 && !__builtin_memcmp(text + start, "cpu", 3) ? CGROUP_CTL_CPU :
            token_length == 6 && !__builtin_memcmp(text + start, "memory", 6) ? CGROUP_CTL_MEMORY :
            token_length == 4 && !__builtin_memcmp(text + start, "pids", 4) ? CGROUP_CTL_PIDS : 0;
        if (!bit) return -EINVAL;
        if (adding) { *enable |= bit; *disable &= ~bit; }
        else { *disable |= bit; *enable &= ~bit; }
    }
    return 0;
}

/** @brief Parse one complete unsigned decimal integer, rejecting signs and suffixes. */
static int command_u64(const char *text, size_t length, uint64_t *out)
{
    if (!length) return -EINVAL;
    uint64_t value = 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = text[i];
        if (c < '0' || c > '9') return -EINVAL;
        uint32_t digit = c - '0';
        if (value > (UINT64_MAX - digit) / 10) return -EINVAL;
        value = value * 10 + digit;
    }
    *out = value;
    return 0;
}

/* Linux memparse syntax, with a page-aligned byte result. */
static int command_memory_limit(const char *text, size_t length, uint64_t *limit)
{
    if (length == 3 && !__builtin_memcmp(text, "max", 3)) {
        *limit = CGROUP_PIDS_UNLIMITED;
        return 0;
    }
    if (!length) return -EINVAL;
    unsigned shift = 0;
    switch (text[length - 1] | 0x20) {
    case 'k': shift = 10; break;
    case 'm': shift = 20; break;
    case 'g': shift = 30; break;
    case 't': shift = 40; break;
    case 'p': shift = 50; break;
    case 'e': if (length < 3 || text[0] != '0' || (text[1] | 0x20) != 'x') shift = 60; break;
    default: break;
    }
    if (shift) --length;
    unsigned base = 10;
    size_t i = 0;
    if (length > 1 && text[0] == '0') {
        base = 8;
        if ((text[1] | 0x20) == 'x') { base = 16; i = 2; }
    }
    if (i >= length) return -EINVAL;
    uint64_t value = 0;
    for (; i < length; ++i) {
        unsigned char c = text[i];
        unsigned digit;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if ((c | 0x20) >= 'a' && (c | 0x20) <= 'f') digit = (c | 0x20) - 'a' + 10u;
        else return -EINVAL;
        if (digit >= base || value > (UINT64_MAX - digit) / base) return -EINVAL;
        value = value * base + digit;
    }
    if (value > ((uint64_t)INT64_MAX >> shift)) {
        *limit = CGROUP_PIDS_UNLIMITED;
        return 0;
    }
    value <<= shift;
    uint64_t pages = value / MEMCG_PAGE_SIZE;
    *limit = pages == INT64_MAX / MEMCG_PAGE_SIZE ? CGROUP_PIDS_UNLIMITED : pages * MEMCG_PAGE_SIZE;
    return 0;
}

/** @brief Parse cpu.max's quota and period tuple. */
static int command_cpu_max(const char *text, size_t length, uint64_t *quota, uint64_t *period)
{
    size_t split = 0;
    while (split < length && !command_space(text[split])) ++split;
    if (!split) return -EINVAL;
    size_t second = split;
    while (second < length && command_space(text[second])) ++second;
    size_t end = second;
    while (end < length && !command_space(text[end])) ++end;
    size_t tail = end;
    while (tail < length && command_space(text[tail])) ++tail;
    if (tail != length) return -EINVAL;
    int rc;
    if (split == 3 && !__builtin_memcmp(text, "max", 3)) *quota = CGROUP_PIDS_UNLIMITED;
    else {
        rc = command_u64(text, split, quota);
        if (rc || *quota < 1000 || *quota > ((1ULL << 44) - 1) / 1000) return -EINVAL;
    }
    if (split == length) return 0;
    rc = command_u64(text + second, end - second, period);
    if (rc || *period < 1000 || *period > 1000000) return -EINVAL;
    return 0;
}

/** @brief Parse and apply a command without moving a task before its final DAC check.
 * @param g Live group under execution ownership.
 * @param file Already authorized writable selector.
 * @param cred Borrowed credentials for cgroup.procs containment.
 * @param bytes Command data. @param length Byte count.
 * @param written Output, changed only when a command commits.
 * @return Zero or negative errno. Task membership and pids state changes hold
 * scheduler_lock; notifications run only after it is released.
 */
static int cgroup_write_command(struct cgroup *g, enum cgroup_file file,
                                const struct fs_access_cred *cred, const struct cgroup_namespace *ns,
                                const void *bytes, uint32_t length, uint32_t *written)
{
    if (!length) return 0;
    if (cgroup_nsdelegate && ns && g == ns->root && file != CG_PROCS && file != CG_SUBTREE)
        return -EPERM;
    if (length > CGROUP_COMMAND_MAX) return -E2BIG;
    const char *text = bytes;
    size_t count = length;
    while (count && command_space(*text)) { ++text; --count; }
    while (count && command_space(text[count-1])) --count;
    if (file == CG_KILL) {
        bool kill;
        int rc=command_bool(text,count,&kill);
        if (rc) return rc;
        if (!kill) return -ERANGE;
        cgroup_kill_subtree(g);
        *written=length;
        return 0;
    }
    uint32_t enable = 0, disable = 0;
    int rc = 0;
    uint32_t value = 0;
    bool freeze = false;
    uint64_t limit = CGROUP_PIDS_UNLIMITED;
    uint64_t quota = CGROUP_PIDS_UNLIMITED, period = g->cpu_period_usec;
    if (file == CG_SUBTREE) rc = command_subtree(text, count, &enable, &disable);
    else if (file == CG_PROCS) rc = command_number(text, count, INT32_MAX, &value);
    else if (file == CG_CPU_MAX) rc = command_cpu_max(text, count, &quota, &period);
    else if (file == CG_CPU_WEIGHT || file == CG_CPU_WEIGHT_NICE)
        rc = command_cpu_weight(text, count, file == CG_CPU_WEIGHT_NICE, &value);
    else if (file == CG_MEMORY_MAX || file == CG_MEMORY_HIGH || file == CG_MEMORY_SWAP_MAX)
        rc = command_memory_limit(text, count, &limit);
    else if (file == CG_FREEZE) rc = command_bool(text, count, &freeze);
    else if (file == CG_PIDS_MAX && (count != 3 || __builtin_memcmp(text, "max", 3))) {
        rc = command_number(text, count, CGROUP_PIDS_MAX, &value);
        limit = value;
    }
    if (rc) return rc;
    if (file == CG_MEMORY_SWAP_MAX) {
        uint64_t flags;
        kernel_spin_lock_irqsave(&cgroup_account_lock, &flags);
        g->memory_swap_max_bytes = limit;
        kernel_spin_unlock_irqrestore(&cgroup_account_lock, flags);
        *written = length;
        return 0;
    }
    uint64_t flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    uint32_t old_subtree_control = g->subtree_control;
    if (file == CG_SUBTREE && (enable || disable)) {
        const struct task *caller = sched_current_task();
        if ((enable | disable) & CGROUP_CTL_CPU) sched_cpu_accounting_sync_locked();
        rc = cgroup_set_subtree_locked(g, enable, disable,
            caller ? caller->fsuid : 0, caller ? caller->fsgid : 0);
        if (!rc && (old_subtree_control ^ g->subtree_control) & CGROUP_CTL_CPU)
            sched_request_reschedule_all_online();
    }
    else if (file == CG_PROCS) rc = cgroup_move_locked(g, value, cred, ns);
    else if (file == CG_PIDS_MAX) g->limit = limit;
    else if (file == CG_FREEZE) cgroup_freeze_locked(g, freeze);
    else if (file == CG_CPU_WEIGHT || file == CG_CPU_WEIGHT_NICE) {
        if (sched_fair_group_reweight) sched_fair_group_reweight(g->fair, value);
        else g->fair->shares = value;
        sched_request_reschedule_all_online();
    }
    else if (file == CG_CPU_MAX) {
        sched_cpu_accounting_sync_locked();
        uint64_t now = fair_now();
        cgroup_cpu_period_sync_locked(g, now);
        if (g->cpu_throttled) {
            uint64_t elapsed = now - g->cpu_throttle_start_usec;
            g->cpu_throttled_usec = elapsed > UINT64_MAX - g->cpu_throttled_usec ?
                UINT64_MAX : g->cpu_throttled_usec + elapsed;
        }
        g->cpu_quota_usec = quota;
        g->cpu_period_usec = period;
        g->cpu_window_usec = 0;
        g->cpu_previous_window_usec = 0;
        g->cpu_period_start_usec = now;
        g->cpu_throttled = false;
        sched_request_reschedule_all_online();
    }
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (rc) return rc;
    if (file == CG_MEMORY_MAX || file == CG_MEMORY_HIGH) {
        struct task *task = sched_current_task();
        bool file_write = task && task->regular_io.active && task->syscall_file &&
            (task->syscall_file->node.flags & STORAGE_NODE_FLAG_CGROUP);
        bool nonblocking = file_write && (task->syscall_file->flags & LINUX_O_NONBLOCK);
        bool *applied = file_write ? &task->regular_io.cgroup_limit_applied : NULL;
        rc = file == CG_MEMORY_HIGH ? cgroup_memory_set_high(g, limit, nonblocking, applied) :
            cgroup_memory_set_limit(g, limit, nonblocking, applied);
        if (rc == KERNEL_SYSCALL_BLOCKED && file == CG_MEMORY_HIGH && file_write)
            task->regular_io.cgroup_command_bytes = length;
        if (rc) return rc;
    }
    uint32_t removed = old_subtree_control & ~g->subtree_control;
    for (struct cgroup *child = g->children; removed && child; child = child->sibling) {
        if (removed & CGROUP_CTL_CPU)
            cgroup_remove_files(child, CG_CPU_MAX, CG_CPU_WEIGHT_NICE, child->cpu_epoch - 1);
        if (removed & CGROUP_CTL_MEMORY) {
            cgroup_remove_files(child, CG_MEMORY_CURRENT, CG_MEMORY_SWAP_EVENTS, child->memory_epoch - 1);
            kernel_poll_readiness_notify();
        }
        if (removed & CGROUP_CTL_PIDS)
            cgroup_remove_files(child, CG_PIDS_MAX, CG_PIDS_LOCAL, child->pids_epoch - 1);
    }
    cgroup2_kick();
    *written = length;
    return 0;
}

/** @brief Write without an OFD using the current credentials on the exact inode. */
static int cgroup_write(void *context, struct storage_node *node, uint64_t offset,
                        const void *bytes, uint32_t length, uint32_t *written)
{
    (void)context; (void)offset;
    *written = 0;
    struct cgroup *g = cgroup_find(node->first_cluster);
    if (!node_live(g, node)) return -ENODEV;
    struct fs_access_cred cred = cgroup_caller_cred();
    int rc = cgroup_control_access(g, node, &cred);
    return rc ? rc : cgroup_write_command(g, node_file(node), &cred, cgroup_current_namespace(),
                                           bytes, length, written);
}

/** @brief Capture write authority or per-open event state for a control.
 * @param context Borrowed hierarchy context. @param node Authorized live inode.
 * @param flags Native open flags. @param state Receives an owned snapshot or NULL.
 * @return Zero or negative errno; a writable open must not proceed without its snapshot.
 */
static int cgroup_file_open(void *context, const struct storage_node *node, uint32_t flags, void **state)
{
    (void)context;
    *state = NULL;
    enum cgroup_file file = node_file(node);
    uint32_t access = flags & LINUX_O_ACCMODE;
    bool writing = controls[file].writable && (access == LINUX_O_WRONLY || access == LINUX_O_RDWR);
    bool memory_events = cgroup_memory_events_file(file);
    if (!writing && file != CG_EVENTS && !memory_events) return 0;
    struct cgroup *g = cgroup_find(node->first_cluster);
    if (!node_live(g, node)) return -ENODEV;
    struct fs_access_cred cred = {0};
    if (writing) {
        cred = cgroup_caller_cred();
        int rc = cgroup_control_access(g, node, &cred);
        if (rc) return rc;
    }
    struct cgroup_control_open *snapshot = kernel_malloc(sizeof(*snapshot));
    if (!snapshot) return -ENOMEM;
    task_groups_retain(cred.groups);
    *snapshot = (struct cgroup_control_open){.cred = cred,
        .ns = writing ? cgroup_namespace_get(cgroup_current_namespace()) : NULL};
    if (file == CG_EVENTS || memory_events) {
        uint64_t lock_flags;
        struct kernel_spinlock *lock = memory_events ? &cgroup_account_lock : &scheduler_lock;
        kernel_spin_lock_irqsave(lock, &lock_flags);
        snapshot->events_seen = cgroup_event_generation(g, file);
        kernel_spin_unlock_irqrestore(lock, lock_flags);
    }
    *state = snapshot;
    return 0;
}

/** @brief Read an open control, acknowledging cgroup.events when read from the start. */
static int cgroup_file_read(void *context, const struct storage_node *node, void *state,
                            uint64_t offset, void *buffer, uint32_t capacity,
                            uint32_t *read, uint64_t mount_flags)
{
    (void)context; (void)mount_flags;
    struct cgroup_control_open *snapshot = state;
    return cgroup_read_control(node, offset, buffer, capacity, read,
                               snapshot ? &snapshot->events_seen : NULL);
}

/** @brief Return Linux kernfs event readiness until the open snapshot is read. */
static bool cgroup_file_poll(void *context, const struct storage_node *node, void *state,
                             short events, bool consume, uint64_t *generation, short *ready)
{
    (void)context; (void)consume;
    enum cgroup_file file = node_file(node);
    bool memory_events = cgroup_memory_events_file(file);
    if (file != CG_EVENTS && !memory_events) return false;
    const struct cgroup_control_open *snapshot = state;
    const struct cgroup *group = cgroup_find(node->first_cluster);
    uint64_t flags;
    struct kernel_spinlock *lock = memory_events ? &cgroup_account_lock : &scheduler_lock;
    kernel_spin_lock_irqsave(lock, &flags);
    *ready = events & (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM);
    uint64_t current = group ? cgroup_event_generation(group, file) : 0;
    if (!node_live(group, node) || snapshot->events_seen != current)
        *ready |= POLLERR | (events & POLLPRI);
    if (generation) *generation = current;
    kernel_spin_unlock_irqrestore(lock, flags);
    return true;
}

/** @brief Use an opened control's original authority for the live inode.
 * Destination access was established at open; cgroup.procs rechecks current
 * ancestor metadata with the captured credentials during the actual move.
 * pids.max updates remain constrained by every ancestor's enforced limit.
 */
static int cgroup_file_write(void *context, struct storage_node *node, void *state, uint64_t offset,
                             const void *bytes, uint32_t length, uint32_t *written)
{
    (void)context; (void)offset;
    *written = 0;
    struct cgroup *g = cgroup_find(node->first_cluster);
    enum cgroup_file file = node_file(node);
    if (!node_live(g, node)) {
        const struct task *task = sched_current_task();
        if (file == CG_MEMORY_HIGH && task && task->regular_io.active &&
            length && task->regular_io.cgroup_command_bytes == length &&
            task->syscall_file && task->syscall_file->node.entry_id == node->entry_id) {
            *written = length;
            return 0;
        }
        return -ENODEV;
    }
    if (!controls[file].writable) return -EPERM;
    const struct cgroup_control_open *snapshot = state;
    return cgroup_write_command(g, file, &snapshot->cred, snapshot->ns, bytes, length, written);
}

/** @brief Release the opener's snapshot and its optional supplementary groups. */
static void cgroup_file_close(void *context, const struct storage_node *node, void *state)
{
    (void)context; (void)node;
    struct cgroup_control_open *snapshot = state;
    task_groups_put(snapshot->cred.groups);
    cgroup_namespace_put(snapshot->ns);
    kernel_free(snapshot);
}

/** @brief Accept zero-length truncation on authorized writable controls as a no-op. */
static int cgroup_truncate(void *context, struct storage_node *node, uint64_t length)
{
    (void)context;
    struct cgroup *g = cgroup_find(node->first_cluster);
    if (!node_live(g, node)) return -ENODEV;
    struct fs_access_cred cred = cgroup_caller_cred();
    int rc = cgroup_control_access(g, node, &cred);
    if (rc) return rc;
    return length ? -EINVAL : 0;
}

static int cgroup_parse_options(const char *options, bool *delegate)
{
    *delegate = false;
    for (const char *start = options; start && *start;) {
        const char *end = start;
        while (*end && *end != ',') ++end;
        size_t n = (size_t)(end - start);
        if (n == sizeof("nsdelegate") - 1 && !__builtin_memcmp(start, "nsdelegate", n))
            *delegate = true;
        else if (n && !(n == sizeof("memory_recursiveprot") - 1 &&
                        !__builtin_memcmp(start, "memory_recursiveprot", n))) return -EINVAL;
        start = *end ? end + 1 : end;
    }
    return 0;
}

int cgroup2_validate_options(const char *options)
{
    bool delegate;
    return cgroup_parse_options(options, &delegate);
}

static int cgroup_remount(void *context, uint64_t flags, const char *options)
{
    (void)context;
    if (flags & ~MS_RDONLY) return -EOPNOTSUPP;
    bool delegate;
    int rc = cgroup_parse_options(options, &delegate);
    if (!rc && !cgroup_current_namespace()) cgroup_nsdelegate = delegate;
    return rc;
}

/** @brief Generated controls apply synchronously; no backing data require a flush. */
static int cgroup_sync(void *context, const struct storage_node *node, bool filesystem, bool data_only)
{
    (void)context; (void)filesystem; (void)data_only;
    return node_live(cgroup_find(node->first_cluster), node) ? 0 : -ENODEV;
}

static const struct vfs_backend_ops cgroup_ops = {
    .lookup = cgroup_lookup, .retain = cgroup_retain, .release = cgroup_release, .same_node = cgroup_same,
    .remount_options = cgroup_remount, .read = cgroup_read, .readdir = cgroup_readdir,
    .readdir_name = cgroup_readdir_name, .permissions = cgroup_permissions, .create_node = cgroup_create,
    .getattr = cgroup_stat, .statfs = cgroup_statfs, .write = cgroup_write, .truncate = cgroup_truncate,
    .file_open = cgroup_file_open, .file_read = cgroup_file_read, .file_write = cgroup_file_write,
    .file_close = cgroup_file_close, .file_poll = cgroup_file_poll,
    .sync = cgroup_sync, .remove_node = cgroup_remove,
};

/** @brief Attach the unified hierarchy at the filesystem context's retained root. */
int cgroup2_create_vfs_mount_in_namespace(const struct cgroup_namespace *ns,
        const char *source, uint64_t flags, const char *options, struct vfs_mount **out)
{
    if (!out) return -EINVAL;
    *out = NULL;
    if (flags & ~(VFS_MOUNT_POLICY_MASK | MS_STRICTATIME)) return -EOPNOTSUPP;
    bool delegate;
    int rc = cgroup_parse_options(options, &delegate);
    if (rc) return rc;
    struct storage_node root = cgroup_node(ns ? ns->root : &cgroup_root, CG_DIR, 0);
    rc = vfs_mount_new(&cgroup_ops, &cgroup_root, NULL, &root, out);
    if (rc) return rc;
    rc = vfs_mount_set_flags(*out, flags);
    if (!rc) rc = vfs_mount_describe(*out, source && *source ? source : "cgroup2", "cgroup2", CGROUP_DEVICE);
    if (rc) { vfs_mount_put(*out); *out = NULL; }
    else if (!cgroup_current_namespace()) cgroup_nsdelegate = delegate;
    return rc;
}

int cgroup2_create_vfs_mount(const char *source, uint64_t flags, const char *options,
                            struct vfs_mount **out)
{
    return cgroup2_create_vfs_mount_in_namespace(cgroup_current_namespace(), source, flags, options, out);
}

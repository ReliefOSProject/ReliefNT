#include <reliefnt/sound_service.h>
#include <reliefnt/landlock.h>
/* Generated procfs with a narrowly scoped optional diagnostic control. */
#include <reliefnt/mm.h>
#include <reliefnt/memory_pressure.h>
#include <reliefnt/module.h>
#include <reliefnt/sched.h>
#include <reliefnt/smp.h>
#include <reliefnt/storage.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/time.h>
#include <reliefnt/userland.h>
#include <reliefnt/version.h>
#include <reliefnt/uts.h>
#include <reliefnt/inventory.h>
#include <reliefnt/text_stream.h>
#include <reliefnt/lock_profile.h>
#include <reliefnt/lock.h>
#include <reliefnt/permissions.h>
#include <reliefnt/random.h>
#include <reliefnt/cgroup.h>
#include <reliefnt/nsfs.h>
#include <reliefnt/pid_namespace.h>
#include <reliefnt/user_namespace.h>
#include <reliefnt/pty.h>
#include <reliefnt/kmsg.h>
#include <reliefos/fs_abi.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/poll.h>
#include "internal.h"
#include <reliefnt/proc_stats.h>
#include <reliefnt/net_namespace.h>

#define PROCFS_PATH_MAX RELIEFOS_FS_PATH_LEN
#define PROCFS_CONTENT_MAX 1024u
#define PROCFS_RANDOM_DIR "/proc/sys/kernel/random"
#define PROCFS_BOOT_ID PROCFS_RANDOM_DIR "/boot_id"
#define PROCFS_UUID PROCFS_RANDOM_DIR "/uuid"

static int proc_text_eq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b && *a == *b) { ++a; ++b; }
    return *a == 0 && *b == 0;
}

/** @brief Identify the two writable UTS sysctl leaves by intrinsic key.
 * @param name Borrowed backend name. @return One for hostname, two for
 * domainname, or zero for other files. No task or namespace is captured.
 */
static int proc_uts_key(const char *name)
{
    if (proc_text_eq(name, "/proc/sys/kernel/hostname")) return 1;
    if (proc_text_eq(name, "/proc/sys/kernel/domainname")) return 2;
    return 0;
}

static void proc_copy(char *dst, uint32_t capacity, const char *src)
{
    uint32_t i = 0;
    if (!dst || !capacity) return;
    while (src && src[i] && i + 1u < capacity) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = 0;
}

static void proc_append_u64(char *dst, uint32_t *pos, uint32_t cap, uint64_t value)
{
    char tmp[24];
    uint32_t n = 0;
    if (!value) {
        if (*pos + 1u < cap) { dst[*pos] = '0'; ++(*pos); dst[*pos] = 0; }
        return;
    }
    while (value && n + 1u < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (value % 10u));
        value /= 10u;
    }
    while (n) {
        if (*pos + 1u >= cap) return;
        dst[*pos] = tmp[--n];
        ++(*pos);
        dst[*pos] = 0;
    }
}

static void proc_append_text(char *dst, uint32_t *pos, uint32_t cap, const char *src)
{
    while (src && *src) {
        if (*pos + 1u >= cap) return;
        dst[*pos] = *src++;
        ++(*pos);
        dst[*pos] = 0;
    }
}

static int proc_asound_card_path(const char *path, uint32_t *ordinal,
                                 const char **leaf)
{
    const char *p;
    uint32_t value = 0;
    if (!path || __builtin_strncmp(path, "/proc/asound/card", 17) != 0)
        return 0;
    p = path + 17;
    if (*p < '0' || *p > '9') return 0;
    do {
        uint32_t digit = (uint32_t)(*p++ - '0');
        if (value > (UINT32_MAX - digit) / 10u) return 0;
        value = value * 10u + digit;
    } while (*p >= '0' && *p <= '9');
    if (ordinal) *ordinal = value;
    if (leaf) *leaf = *p == '/' ? p + 1 : p;
    return *p == 0 || *p == '/';
}

static int proc_asound_card_exists(uint32_t ordinal)
{
    uint32_t token;
    return sound_service_card_snapshot(ordinal, &token, NULL) == 0;
}

/** @brief Identify an explicit per-thread directory without libc substring calls.
 * @param path Required intrinsic key. @return True for task/TID or thread-self paths.
 */
static bool proc_thread_path(const char *path)
{
    if (!__builtin_strncmp(path, "/proc/thread-self", 17))
        return true;
    for (const char *p = path; *p; ++p)
        if (!__builtin_strncmp(p, "/task/", 6))
            return true;
    return false;
}

/** @brief Parse process/thread keys and validate thread-group membership.
 * @param path Nullable intrinsic proc pathname. @param file_name Optional leaf output.
 * @param pid Optional resolved PID/TID output, cleared on failure.
 * @return Two for a valid task-shaped key, zero otherwise; no lifetime transfer.
 */
static int proc_path_kind(const char *path, const char **file_name, uint32_t *pid,
                          const struct pid_namespace *pid_ns)
{
    if (pid)
        *pid = 0;
    if (file_name)
        *file_name = NULL;
    if (!path || __builtin_strncmp(path, "/proc/", 6))
        return 0;
    const char *p = path + 6;
    struct task *task = NULL;
    uint32_t value = 0;
    bool thread_view = false;
    if (!__builtin_strncmp(p, "self", 4) && (!p[4] || p[4] == '/')) {
        task = sched_current_task();
        if (task)
            value = pid_namespace_tgid_nr(task, pid_ns);
        p += 4;
    } else if (!__builtin_strncmp(p, "thread-self", 11) && (!p[11] || p[11] == '/')) {
        task = sched_current_task();
        if (task)
            value = pid_namespace_task_nr(task, pid_ns);
        p += 11;
        thread_view = true;
    } else {
        if (*p < '1' || *p > '9')
            return 0;
        while (*p >= '0' && *p <= '9') {
            uint32_t digit = (uint32_t)(*p++ - '0');
            if (value > (UINT32_MAX - digit) / 10)
                return 0;
            value = value * 10 + digit;
        }
        if (*p && *p != '/')
            return 0;
    }
    if (!value)
        return 0;
    task = pid_namespace_find_task(pid_ns, value, true);
    if (!task) return 0;
    if (task && task->pid != sched_task_tgid(task))
        thread_view = true;
    if (thread_view &&
        (*p && (!__builtin_strcmp(p, "/task") || !__builtin_strncmp(p, "/task/", 6))))
        return 0;
    if (*p == '/' && !__builtin_strncmp(p + 1, "task/", 5)) {
        struct task *leader = pid_namespace_find_task(pid_ns, value, false);
        p += 6;
        uint32_t tid = 0;
        if (!leader || *p < '1' || *p > '9')
            return 0;
        while (*p >= '0' && *p <= '9') {
            uint32_t d = *p++ - '0';
            if (tid > (UINT32_MAX - d) / 10)
                return 0;
            tid = tid * 10 + d;
        }
        if (*p && *p != '/')
            return 0;
        task = pid_namespace_find_task(pid_ns, tid, true);
        if (!task || sched_task_tgid(task) != sched_task_tgid(leader))
            return 0;
        value = tid;
        if (*p && (!__builtin_strcmp(p, "/task") || !__builtin_strncmp(p, "/task/", 6)))
            return 0;
    }
    if (pid)
        *pid = task->pid;
    if (file_name && *p == '/')
        *file_name = p + 1;
    return 2;
}

static const struct pid_namespace *proc_current_pid_namespace(void)
{
    struct task *task = sched_current_task();
    return task ? task->pid_ns : NULL;
}

/** @brief Borrow a validated task and leaf while execution prevents reaping.
 * @param path Proc key. @param leaf Required output. @return Task or NULL.
 */
struct task *proc_view_task(const char *path, const char **leaf,
                            const struct pid_namespace *pid_ns)
{
    uint32_t pid = 0;
    return proc_path_kind(path, leaf, &pid, pid_ns) ? sched_find(pid) : NULL;
}

/** @brief Classify a namespace control on an intrinsic proc inode key.
 * @param name Borrowed provider key. @param target Optional live task output.
 * @return Kind plus one, or zero for other leaves. With a target output,
 * validate the task path while execution ownership prevents reaping. Without
 * it, classify the retained leaf after PID retirement for immediate commit.
 */
static int proc_userns_key(const char *name, struct task **target,
                           const struct pid_namespace *pid_ns)
{
    const char *leaf = name;
    for (const char *p = name; *p; ++p)
        if (*p == '/') leaf = p + 1;
    int kind = proc_text_eq(leaf, "uid_map") ? USER_NAMESPACE_UID_MAP + 1 :
        proc_text_eq(leaf, "gid_map") ? USER_NAMESPACE_GID_MAP + 1 :
        proc_text_eq(leaf, "setgroups") ? USER_NAMESPACE_SETGROUPS + 1 : 0;
    if (kind && target) *target = proc_view_task(name, &leaf, pid_ns);
    return kind;
}

/** @brief Resolve a live task-relative OOM control key.
 * @param name Intrinsic key. @param task Optional borrowed live target output.
 * @return One for oom_score_adj, two for oom_score, or zero for other keys.
 * Execution ownership pins a returned target; retained proc inode identity
 * must be checked by the pseudo provider before calling this helper.
 */
static int proc_oom_key(const char *name, struct task **task,
                        const struct pid_namespace *pid_ns)
{
    const char *file = NULL; uint32_t pid = 0;
    int kind = proc_path_kind(name, &file, &pid, pid_ns);
    if ((kind != 2 && kind != 3) || !file) return 0;
    int which = proc_text_eq(file, "oom_score_adj") ? 1 : proc_text_eq(file, "oom_score") ? 2 : 0;
    if (which && task) *task = kind == 3 ? sched_current_task() : sched_find(pid);
    return which;
}

/**
 * @brief Fill buffer with the complete content of a fixed proc file.
 * @param path Absolute kernel pathname of the fixed proc file.
 * @param buffer Writable kernel buffer, always NUL-terminated on return.
 * @param capacity Nonzero byte capacity of buffer.
 * @return Zero with the file content in buffer, or negative ENOENT for paths
 * this generator does not own. The filesystem list includes devpts and cgroup2.
 */
static int proc_fill_content(const char *path, char *buffer, uint32_t capacity)
{
    enum printk_sysctl log_control = printk_sysctl_key(path);
    if (log_control != PRINTK_SYSCTL_NONE)
        return printk_sysctl_read(log_control, buffer, capacity);
    uint32_t pos = 0;
    buffer[0] = 0;
    if (proc_text_eq(path, "/proc/cmdline")) {
        /* Linux cmdline_proc_show prints saved_command_line as one line. */
        const char *cmdline = userland_boot_cmdline();
        if (cmdline && cmdline[0]) {
            proc_append_text(buffer, &pos, capacity, cmdline);
            proc_append_text(buffer, &pos, capacity, "\n");
        }
        return 0;
    }
    if (proc_text_eq(path, "/proc/uptime")) {
        uint64_t busy, idle;
        sched_cpu_ticks(&busy, &idle);
        uint64_t ms = time_uptime_ms();
        proc_append_u64(buffer, &pos, capacity, ms / 1000u);
        proc_append_text(buffer, &pos, capacity, ".");
        proc_append_u64(buffer, &pos, capacity, (ms % 1000u) / 100u);
        proc_append_text(buffer, &pos, capacity, " ");
        proc_append_u64(buffer, &pos, capacity, idle / RELIEFNT_TICK_HZ);
        proc_append_text(buffer, &pos, capacity, ".");
        uint64_t fraction = (idle % RELIEFNT_TICK_HZ) * 100 / RELIEFNT_TICK_HZ;
        if (fraction < 10) proc_append_text(buffer, &pos, capacity, "0");
        proc_append_u64(buffer, &pos, capacity, fraction);
        proc_append_text(buffer, &pos, capacity, "\n");
        return 0;
    }
    if (proc_text_eq(path, "/proc/version")) {
        const struct reliefos_system_info *info = reliefnt_system_info();
        if (info) proc_append_text(buffer, &pos, capacity, info->kernel_name);
        proc_append_text(buffer, &pos, capacity, " version ");
        if (info) proc_append_text(buffer, &pos, capacity, info->kernel_version);
        proc_append_text(buffer, &pos, capacity, " (");
        if (info) proc_append_text(buffer, &pos, capacity, info->build_time);
        proc_append_text(buffer, &pos, capacity, ")\n");
        return 0;
    }
    if (proc_text_eq(path, "/proc/filesystems")) {
        proc_append_text(buffer, &pos, capacity, "\text2\n\text4\n\tvfat\n\texfat\n\tiso9660\n");
#ifdef CONFIG_SQUASHFS
        proc_append_text(buffer, &pos, capacity, "\tsquashfs\n");
#endif
        proc_append_text(buffer, &pos, capacity, "nodev\tproc\nnodev\tdevfs\nnodev\tdevtmpfs\nnodev\tdevpts\nnodev\tcgroup2\nnodev\tsysfs\nnodev\ttmpfs\n");
#ifdef CONFIG_PSTORE
        proc_append_text(buffer, &pos, capacity, "nodev\tpstore\n");
#endif
#ifdef CONFIG_FUSE_FS
        proc_append_text(buffer, &pos, capacity, "nodev\tfuse\n\tfuseblk\n");
#endif
        return 0;
    }
    if (proc_text_eq(path, "/proc/asound/cards")) {
        uint32_t ordinal = 0;
        struct audio_card_identity identity;
        while (sound_service_card_snapshot(ordinal, NULL, &identity) == 0) {
            proc_append_u64(buffer, &pos, capacity, ordinal);
            proc_append_text(buffer, &pos, capacity, " [");
            proc_append_text(buffer, &pos, capacity, identity.id);
            proc_append_text(buffer, &pos, capacity, "]: ");
            proc_append_text(buffer, &pos, capacity, identity.name);
            proc_append_text(buffer, &pos, capacity, "\n");
            ++ordinal;
        }
        return 0;
    }
    if (proc_text_eq(path, "/proc/sys/kernel/hostname") ||
        proc_text_eq(path, "/proc/sys/kernel/domainname")) {
        char hostname[65], domainname[65];
        linux_uts_names(hostname, domainname);
        proc_append_text(buffer, &pos, capacity,
                         proc_text_eq(path, "/proc/sys/kernel/hostname") ? hostname : domainname);
        proc_append_text(buffer, &pos, capacity, "\n");
        return 0;
    }
    if (proc_text_eq(path, "/proc/sys/kernel/ostype") ||
        proc_text_eq(path, "/proc/sys/kernel/osrelease") ||
        proc_text_eq(path, "/proc/sys/kernel/version")) {
        const struct reliefos_system_info *info = reliefnt_system_info();
        const char *value = proc_text_eq(path, "/proc/sys/kernel/ostype") ? LINUX_UTS_SYSNAME :
            !info ? "" :
            proc_text_eq(path, "/proc/sys/kernel/version") ? info->build_time :
            info->kernel_version;
        proc_append_text(buffer, &pos, capacity, value);
        proc_append_text(buffer, &pos, capacity, "\n");
        return 0;
    }
    /* Linux kernel.overflowuid/overflowgid: the IDs substituted for unmapped
     * 16-bit uids/gids. The upstream default is 65534. */
    if (proc_text_eq(path, "/proc/sys/kernel/overflowuid") ||
        proc_text_eq(path, "/proc/sys/kernel/overflowgid")) {
        proc_append_text(buffer, &pos, capacity, "65534\n");
        return 0;
    }
    return -2;
}

int proc_lookup(const char *path, struct storage_node *out)
{
    return proc_lookup_ns(path, out, proc_current_pid_namespace());
}

/**
 * @brief Read one slice of a UUID v4 from the kernel random source.
 * @param boot_scoped Reuse the boot-wide ID instead of generating a new UUID for this read.
 * @param offset Byte position including the final newline.
 * @param buffer Kernel destination; may be NULL only if length is zero.
 * @param length Writable byte capacity.
 * @param out_read Optional byte count, already cleared by proc_read.
 * @return Zero or a negative entropy-source error. For boot_id the first successful
 * nonempty read publishes the ID under an IRQ-safe lock for the rest of the boot.
 */
static int proc_uuid_read(bool boot_scoped, uint64_t offset, void *buffer, uint32_t length,
                          uint32_t *out_read)
{
    enum { uuid_text_length = sizeof("00000000-0000-0000-0000-000000000000\n") - 1 };
    static struct kernel_spinlock lock = KERNEL_SPINLOCK_INIT;
    static uint8_t boot_id[16];
    static bool ready;
    uint8_t bytes[sizeof(boot_id)];
    int rc;

    if (!length || offset >= uuid_text_length) return 0;
    if (boot_scoped) {
        uint64_t flags;
        rc = 0;
        kernel_spin_lock_irqsave(&lock, &flags);
        if (!ready) {
            rc = kernel_random_fill(boot_id, sizeof(boot_id));
            ready = !rc;
        }
        if (!rc) __builtin_memcpy(bytes, boot_id, sizeof(bytes));
        kernel_spin_unlock_irqrestore(&lock, flags);
    } else {
        rc = kernel_random_fill(bytes, sizeof(bytes));
    }
    if (rc) return rc;

    bytes[6] = (bytes[6] & 0x0f) | 0x40; /* Version 4. */
    bytes[8] = (bytes[8] & 0x3f) | 0x80; /* RFC UUID variant. */
    struct text_stream stream = {.offset = offset, .buffer = buffer, .capacity = length};
    for (unsigned i = 0; i < sizeof(bytes); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) text_string(&stream, "-");
        text_hex(&stream, bytes[i], 2);
    }
    text_string(&stream, "\n");
    if (out_read) *out_read = stream.written;
    return 0;
}

/**
 * @brief Parse a proc fd link without accepting overflow or trailing text.
 * @param file Task-relative pathname, nullable.
 * @return Descriptor number or negative ENOENT.
 */
static int proc_fd_number(const char *file)
{
    uint32_t fd = 0;
    if (!file || __builtin_strncmp(file, "fd/", 3) || !file[3]) return -2;
    for (const char *p = file + 3; *p; ++p) {
        if (*p < '0' || *p > '9' || fd >= SCHED_NR_OPEN) return -2;
        fd = fd * 10 + (uint32_t)(*p - '0');
    }
    return fd < SCHED_NR_OPEN ? (int)fd : -2;
}

/** @brief Render a retained inode relative to the caller's actual root.
 * @param object Borrowed held object; anonymous provider labels are allowed.
 * @param target Writable diagnostic output, including a terminating NUL.
 * @param capacity Available bytes including NUL and any deleted suffix.
 * @return Zero or negative errno, without namespace lookup or I/O. Execution
 * ownership protects the caller root; temporary path references are balanced.
 */
int proc_object_target(const struct vfs_path *object, char *target, uint32_t capacity)
{
    struct vfs_namespace *ns=vfs_path_namespace(object);
    if(!ns)return vfs_path_format_link(NULL,NULL,object,target,capacity);
    struct task *caller=sched_current_task();struct vfs_path root={0};int rc=0;
    const struct vfs_path *caller_root=caller ? &sched_task_paths(caller)->root : NULL;
    if(caller_root && vfs_path_node(caller_root))vfs_path_get(caller_root,&root);
    else rc=vfs_namespace_root(ns,&root);
    if(!rc)rc=vfs_path_format_link(ns,&root,object,target,capacity);
    vfs_path_put(&root);return rc;
}

/**
 * @brief Resolve named file and terminal descriptors for procfs readlink.
 * @param task Existing task whose descriptor table is protected by the execution lock.
 * @param fd Descriptor number.
 * @param target Writable diagnostic buffer.
 * @param capacity Bytes available in target, including NUL.
 * @return Zero on success, negative ENOENT for closed or unnamed descriptors.
 */
static int proc_fd_target(struct task *task, int fd, char *target,uint32_t capacity)
{
    struct task_pty_fd *pty = task_pty_fd_for_fd(task, fd);
    if (pty && pty->pty_id && pty->endpoint) {
        if(pty->description && vfs_path_node(&pty->description->path_ref)) {
            int rc=proc_object_target(&pty->description->path_ref,target,capacity);
            if(rc!=-EOPNOTSUPP)return rc;
        }
        const char *prefix = pty->endpoint == TASK_PTY_ENDPOINT_MASTER ? "/dev/ptmx" :
            pty_vt_number(pty->pty_id) ? "/dev/tty" : "/dev/pts/";
        proc_copy(target, capacity, prefix);
        if (pty->endpoint == TASK_PTY_ENDPOINT_SLAVE) {
            uint32_t pos = 0;
            while (target[pos]) ++pos;
            proc_append_u64(target, &pos, capacity, pty->pty_id);
        }
        return 0;
    }
    struct task_file *file = task_file_for_fd(task, fd);
    if (file && file->socket_ino) {
        uint32_t pos = 0;
        target[0] = 0;
        proc_append_text(target, &pos, capacity, "socket:[");
        proc_append_u64(target, &pos, capacity, file->socket_ino);
        proc_append_text(target, &pos, capacity, "]");
        return 0;
    }
    if(file && vfs_path_node(&file->path_ref)) {
        int rc=proc_object_target(&file->path_ref,target,capacity);
        if(rc!=-EOPNOTSUPP)return rc;
    }
    if (!file || !file->path[0]) return -2;
    proc_copy(target, capacity, file->path);
    return 0;
}

/** @brief Recognize a live process mount view and optionally return its task.
 * @param path Intrinsic proc inode key, independent of visible attachment.
 * @param target Optional borrowed target task output, cleared on failure.
 * @return One for mounts, two for mountinfo, zero otherwise. The caller holds
 * execution ownership; task identity is separately pinned by the proc inode.
 */
static int proc_mount_view(const char *path,struct task **target,
                           const struct pid_namespace *pid_ns)
{
    if(target)*target=NULL;
    const char *file = NULL;
    uint32_t pid = 0;
    int kind = proc_path_kind(path, &file, &pid, pid_ns);
    struct task *task=pid ? sched_find(pid) : NULL;
    if ((kind != 2 && kind != 3) || !file || !task) return 0;
    int view=proc_text_eq(file, "mounts") ? 1 : proc_text_eq(file, "mountinfo") ? 2 : 0;
    if(view && target)*target=task;
    return view;
}

struct proc_open_view {
    struct vfs_namespace *ns; struct vfs_path root; bool mountinfo;
    uint64_t mount_generation;
    void *memory;
    const char *inotify_control;
    void *network_control;
    bool namespace_control;
    struct user_namespace_file namespace_file;
    bool score_valid; int score;
    char *text;
    uint64_t text_size;
    const char *statistics_key;
    struct net_namespace *statistics_net;
    bool statistics_read;
#ifdef CONFIG_LOCK_STAT
    void *lock_stats;
#endif
};

/** @brief Resolve refreshable statistics to permanent keys, without retaining a PID.
 * @param name Authorized intrinsic key. @return Static key or NULL.
 */
static const char *proc_statistics_key(const char *name)
{
    static const char *const keys[] = {
        "/proc/stat", "/proc/loadavg", "/proc/diskstats", "/proc/net/dev"
    };
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
        if (proc_text_eq(name, keys[i])) return keys[i];
    return NULL;
}

/** @brief Atomically replace a generated file's bytes after a complete render.
 * @param state Owned open state, execution-serialized by VFS.
 * @param name Intrinsic key. @param pid_ns Borrowed PID scope for initial capture.
 * @return Zero or producer/allocation errno, preserving the previous bytes on failure.
 */
static int proc_capture_text(struct proc_open_view *state, const char *name,
                             const struct pid_namespace *pid_ns)
{
    uint32_t capacity = 4096;
    for (;;) {
        char *text = kernel_malloc(capacity);
        if (!text) return -ENOMEM;
        struct text_stream stream = {.buffer = text, .capacity = capacity};
        int rc = proc_text_eq(name, "/proc/net/dev") ?
            net_proc_emit_ns(&stream, "dev", state->statistics_net) :
            proc_extra_emit_ns(name, &stream, pid_ns);
        if (rc) { kernel_free(text); return rc; }
        if (stream.position <= capacity) {
            kernel_free(state->text);
            state->text = text;
            state->text_size = stream.written;
            return 0;
        }
        kernel_free(text);
        if (stream.position > UINT32_MAX / 2) return -ENOMEM;
        capacity = (uint32_t)stream.position * 2;
    }
}

/** @brief Capture a mount view, generated leaf or diagnostic snapshot at open.
 * @param name Intrinsic authorized proc inode key, independent of attachment.
 * @param flags Sanitized status flags, borrowed and unchanged.
 * @param out Required owned output; legacy stateless files return NULL.
 * @return Zero or negative errno with empty output on failure. Mount views
 * retain the target's graph and root; namespace controls retain the credential
 * scope and opener authority; generated leaves and diagnostics capture bytes,
 * while inotify controls retain a static key and read the current policy.
 * Network controls retain the opening network and stable interface index,
 * with current credentials checked against that target on each operation.
 * Namespace ownership outlives its retained paths; final release drops this
 * path even after task exit. Execution-owned, without graph locks across
 * renderers; partition metadata may perform I/O and return its native errno.
 */
int proc_file_open_ns(const char *name,uint32_t flags,void **out,
                      const struct pid_namespace *pid_ns)
{
    (void)flags;if(!out)return -RELIEFOS_EINVAL;*out=NULL;
    if (proc_text_eq(name, "/proc/kmsg")) {
        if (!task_ns_capable(sched_current_task(), NULL, CAP_SYSLOG)) return -EPERM;
        return (flags & LINUX_O_ACCMODE) == LINUX_O_RDONLY ? 0 : -EACCES;
    }
    if (proc_uts_key(name) && (flags & LINUX_O_ACCMODE) != LINUX_O_RDONLY) {
        struct task *caller = sched_current_task();
        if (!caller || caller->euid) return -EACCES;
    }
    struct task *namespace_task = NULL;
    int namespace_kind = proc_userns_key(name, &namespace_task, pid_ns);
    if (namespace_kind) {
        if (!namespace_task || (namespace_task->flags & TASK_FLAG_RESOURCES_RELEASED)) return -ESRCH;
        struct proc_open_view *state = kernel_malloc(sizeof(*state));
        if (!state) return -ENOMEM;
        *state = (struct proc_open_view){.namespace_control = true};
        int rc = user_namespace_file_open(namespace_task->user_ns, sched_current_task(),
            namespace_kind - 1, (flags & LINUX_O_ACCMODE) != LINUX_O_RDONLY,
            &state->namespace_file);
        if (rc) { kernel_free(state); return rc; }
        *out = state;
        return 0;
    }
    if (proc_memory_is_file(name)) {
        if ((flags & LINUX_O_ACCMODE) != LINUX_O_RDONLY || (flags & LINUX_O_TRUNC))
            return -RELIEFOS_EROFS;
        struct proc_open_view *state = kernel_malloc(sizeof(*state));
        if (!state) {  return -RELIEFOS_ENOMEM; }
        *state = (struct proc_open_view){0};
        int rc = proc_memory_open(name, &state->memory);
        if (rc) { kernel_free(state); return rc; }
        *out = state; return 0;
    }
#ifdef CONFIG_LOCK_STAT
    if (proc_text_eq(name, "/proc/reliefnt/lock_stats")) {
        /* Controls need no view and must remain usable under memory pressure. */
        if ((flags & LINUX_O_ACCMODE) == LINUX_O_WRONLY) return 0;
        struct proc_open_view *state=kernel_malloc(sizeof(*state));
        if (!state) return -RELIEFOS_ENOMEM;
        *state=(struct proc_open_view){0};
        int rc=lock_profile_view_new(&state->lock_stats);
        if (rc) { kernel_free(state); return rc; }
        *out=state; return 0;
    }
#endif
    if (((flags & LINUX_O_ACCMODE) != LINUX_O_RDONLY || (flags & LINUX_O_TRUNC)) &&
        !proc_control_immediate(name)) return -RELIEFOS_EROFS;
    if (proc_network_kind && proc_network_kind(name) == 1) {
        struct proc_open_view *state = kernel_malloc(sizeof(*state));
        if (!state) return -ENOMEM;
        *state = (struct proc_open_view){0};
        int rc = proc_network_open(name, flags, &state->network_control);
        if (rc) { kernel_free(state); return rc; }
        *out = state;
        return 0;
    }
    const char *inotify_key = proc_inotify_key ? proc_inotify_key(name) : NULL;
    if (inotify_key) {
        if ((flags & LINUX_O_ACCMODE) == LINUX_O_WRONLY) return 0;
        struct proc_open_view *state = kernel_malloc(sizeof(*state));
        if (!state) return -RELIEFOS_ENOMEM;
        *state = (struct proc_open_view){.inotify_control = inotify_key};
        *out = state; return 0;
    }
    struct task *score_task = NULL;
    if (proc_oom_key(name, &score_task, pid_ns) == 2) {
        int score = oom_proc_score_for_task(score_task);
        if (score < 0) return score;
        struct proc_open_view *state = kernel_malloc(sizeof(*state));
        if (!state) return -RELIEFOS_ENOMEM;
        *state = (struct proc_open_view){.score_valid = true, .score = score};
        *out = state; return 0;
    }

    if (proc_extra_kind_ns(name, pid_ns) == 1) {
        struct proc_open_view *state = kernel_malloc(sizeof(*state));
        if (!state)
            return -RELIEFOS_ENOMEM;
        *state = (struct proc_open_view){0};
        state->statistics_key = proc_statistics_key(name);
        if (proc_text_eq(name, "/proc/net/dev")) {
            struct task *caller = sched_current_task();
            state->statistics_net = net_namespace_get(caller ? caller->net_ns : NULL);
        }
        int rc = proc_capture_text(state, name, pid_ns);
        if (rc) {
            net_namespace_put(state->statistics_net);
            kernel_free(state);
            return rc;
        }
        *out = state;
        return 0;
    }
    struct task *task=NULL;int view=proc_mount_view(name,&task,pid_ns);if(!view)return 0;
    const struct task_fs_paths *paths=sched_task_paths(task);
    if(!paths->ns || !vfs_path_node(&paths->root))return -RELIEFOS_ENOENT;
    struct proc_open_view *state=kernel_malloc(sizeof(*state));if(!state)return -RELIEFOS_ENOMEM;
    *state=(struct proc_open_view){.ns=vfs_namespace_get(paths->ns),.mountinfo=view==2,
                                   .mount_generation=paths->ns->mount_generation};
    vfs_path_get(&paths->root,&state->root);*out=state;return 0;
}

int proc_file_open(const char *name, uint32_t flags, void **out)
{
    return proc_file_open_ns(name, flags, out, proc_current_pid_namespace());
}

/** @brief Read a captured mount view, live control or diagnostic snapshot.
 * @param value Required borrowed capture, independent of target PID liveness.
 * @param offset Byte position in the mount graph or fixed diagnostic view.
 * @param buffer Kernel-accessible destination, nullable at zero capacity.
 * @param capacity Available output bytes.
 * @param read Required output count, cleared before validation.
 * @return Renderer status or negative EINVAL. Does not look up a PID, change
 * the captured root or process diagnostic data, or transfer ownership. Global statistics refresh
 * on a new nonempty read at offset zero, with partial reads sharing one sample. Execution-owned,
 * no graph locks across renderer allocation or filesystem policy callbacks.
 */
int proc_file_read(void *value,uint64_t offset,void *buffer,uint32_t capacity,uint32_t *read)
{
    if(!read)return -RELIEFOS_EINVAL;*read=0;
    struct proc_open_view *state=value;if(!state)return -RELIEFOS_EINVAL;
    if (state->network_control) {
        if (!buffer && capacity) return -EINVAL;
        struct text_stream stream = {.offset = offset, .buffer = buffer, .capacity = capacity};
        int rc = proc_network_read(state->network_control, &stream);
        if (!rc) *read = stream.written;
        return rc;
    }
    if (state->namespace_control)
        return user_namespace_file_read(&state->namespace_file, offset, buffer, capacity, read);
    if (state->inotify_control) {
        if (!buffer && capacity) return -RELIEFOS_EINVAL;
        struct text_stream stream = {.offset=offset,.buffer=buffer,.capacity=capacity};
        int rc = proc_inotify_emit(state->inotify_control, &stream);
        if (!rc) *read = stream.written;
        return rc;
    }
    if (state->memory) return proc_memory_read(state->memory,offset,buffer,capacity,read);
    if (state->score_valid) {
        if (!buffer && capacity) return -RELIEFOS_EINVAL;
        struct text_stream stream = {.offset=offset,.buffer=buffer,.capacity=capacity};
        text_signed(&stream,state->score); text_string(&stream,"\n");
        *read=stream.written; return 0;
    }
#ifdef CONFIG_LOCK_STAT
    if (state->lock_stats) return lock_profile_view_read(state->lock_stats,offset,buffer,capacity,read);
#endif
    if (state->text) {
        if (!buffer && capacity)
            return -RELIEFOS_EINVAL;
        if (capacity && state->statistics_key) {
            if (!offset && state->statistics_read) {
                int rc = proc_capture_text(state, state->statistics_key, NULL);
                if (rc) return rc;
            }
            state->statistics_read = true;
        }
        uint64_t n = offset < state->text_size ? state->text_size - offset : 0;
        if (n > capacity)
            n = capacity;
        if (n)
            __builtin_memcpy(buffer, state->text + offset, n);
        *read = (uint32_t)n;
        return 0;
    }
    return vfs_read_mount_table(state->ns,&state->root,state->mountinfo,offset,buffer,capacity,read);
}

/** @brief Commit a namespace control against its captured scope and authority.
 * @param value Borrowed open capture, independent of subsequent PID reuse.
 * @param offset Byte position. @param buffer Validated input bytes.
 * @param length Byte count. @param written Required count output, cleared.
 * @return Captured status. EOPNOTSUPP requests stateless fallback only when
 * proc_file_owns_write is false. Execution ownership serializes publication.
 */
int proc_file_write(void *value,uint64_t offset,const void *buffer,uint32_t length,uint32_t *written)
{
    if (!written) return -EINVAL;
    *written = 0;
    struct proc_open_view *state = value;
    if (state && state->network_control)
        return proc_network_write(state->network_control, offset, buffer, length, written);
    if (!state || !state->namespace_control) return -EOPNOTSUPP;
    return user_namespace_file_write(&state->namespace_file, sched_current_task(),
                                     offset, buffer, length, written);
}

/** @copydoc proc_file_owns_write */
bool proc_file_owns_write(void *value)
{
    const struct proc_open_view *state = value;
    return state && (state->namespace_control || state->network_control);
}

/** @brief Report mount graph readiness for one captured open description.
 * @param value Borrowed capture, including non-mount generated files.
 * @param events Requested poll bits. @param consume Acknowledge graph changes.
 * @param generation Optional output for the current graph generation.
 * @param ready Required output with filtered readiness and unconditional errors.
 * @return True for mount views; false asks VFS for ordinary readiness.
 * Each dup shares this capture. Reads leave its pending notification intact.
 */
bool proc_file_poll(void *value,short events,bool consume,uint64_t *generation,short *ready)
{
    struct proc_open_view *state=value;
    if(!state || !state->ns)return false;
    uint64_t current=state->ns->mount_generation;
    if(generation)*generation=current;
    *ready=events&(POLLIN|POLLRDNORM);
    if(state->mount_generation!=current) {
        *ready|=POLLERR|(events&POLLPRI);
        if(consume)state->mount_generation=current;
    }
    return true;
}

/** @brief Release an open view after the final shared OFD reference.
 * @param value Owned optional captured state; NULL is ignored.
 * Drops the retained namespace credentials, viewing root and graph, even if
 * the target already exited.
 * Caller holds execution ownership without a graph, scheduler or module lock.
 */
void proc_file_close(void *value)
{
    struct proc_open_view *state=value;if(!state)return;
    if (state->network_control) {
        proc_network_close(state->network_control);
        kernel_free(state);
        return;
    }
    if (state->namespace_control) {
        user_namespace_file_close(&state->namespace_file);
        kernel_free(state);
        return;
    }
    if (state->memory) { proc_memory_close(state->memory); kernel_free(state); return; }
    if (state->score_valid) { kernel_free(state); return; }
#ifdef CONFIG_LOCK_STAT
    if (state->lock_stats) { lock_profile_view_free(state->lock_stats); kernel_free(state); return; }
#endif
    kernel_free(state->text);
    net_namespace_put(state->statistics_net);
    vfs_path_put(&state->root);
    vfs_namespace_put(state->ns);kernel_free(state);
}

/** @brief Map scheduler states to Linux proc characters, never expose private enums. */
static char proc_state(const struct task *task)
{
    return task->state == TASK_EXITED    ? 'Z'
           : task->state == TASK_STOPPED ? 'T'
           : task->state == TASK_BLOCKED ? 'S'
                                         : 'R';
}
/**
 * @brief Read argv or environment bytes from the original exec stack range.
 * @param task Target task pinned by the kernel execution lock.
 * @param s Output slice; offsets and lengths are bytes, including embedded NULs.
 * @param environment Select environment instead of argument bounds.
 * @return Zero or EIO when an unreadable page precedes all output.
 */
static int proc_mm_strings(struct task *task, struct text_stream *s, bool environment)
{
    struct task_address_space_state *mm = sched_task_mm(task);
    uint64_t start = environment ? mm->env_start : mm->arg_start;
    uint64_t end = environment ? mm->env_end : mm->arg_end;
    if (task->state == TASK_EXITED || !mm->as.cr3 || end <= start)
        return 0;
    uint64_t size = end - start;
    if (s->offset >= size)
        return 0;
    uint64_t position = start + s->offset;
    while (position < end && s->written < s->capacity) {
        if (!address_space_user_page_readable(&mm->as, position))
            return s->written ? 0 : -5;
        uint64_t phys = address_space_user_page_phys(&mm->as, position);
        const char *page = paging_kernel_direct_map(phys);
        if (!phys || !page)
            return s->written ? 0 : -5;
        uint32_t count = 4096 - (uint32_t)(position & 4095);
        if (count > end - position)
            count = (uint32_t)(end - position);
        if (count > s->capacity - s->written)
            count = s->capacity - s->written;
        __builtin_memcpy(s->buffer + s->written, page + (position & 4095), count);
        s->written += count;
        position += count;
    }
    return 0;
}
/** @brief Apply READ_FSCREDS using the target's owning user namespace.
 * @param caller Execution-owned reader. @param target Stable target task.
 * @return True for the same thread group, target-scoped PTRACE authority, or
 * matching filesystem IDs and same-namespace commoncap subset authorization.
 * Foreign thread groups must also be descendants of the reader's Landlock domain.
 */
bool proc_stat_mm_visible(struct task *caller, struct task *target)
{
    if (!caller)
        return false;
    if (sched_task_tgid(caller) == sched_task_tgid(target))
        return true;
    if (!landlock_ptrace_allowed(caller, target))
        return false;
    bool privileged = task_ns_capable(caller, target->user_ns, CAP_SYS_PTRACE);
    if (!privileged && (caller->fsuid != target->uid || caller->fsuid != target->euid ||
                        caller->fsuid != target->suid || caller->fsgid != target->gid ||
                        caller->fsgid != target->egid || caller->fsgid != target->sgid ||
                        sched_task_mm(target)->nondumpable))
        return false;
    return privileged || (caller->user_ns == target->user_ns &&
        !(target->cap_permitted & ~caller->cap_effective));
}

/** @brief Pin the exact file path referenced by an authorized process FD.
 * @param target Borrowed task, stable under the execution transaction.
 * @param fd Descriptor in that task, with no borrowed OFD escaping the call.
 * @param out Empty output receiving one independently owned path reference.
 * @return Zero, EACCES before inspecting a foreign FD, ENOENT for missing task,
 * descriptor or object path, or EINVAL for a missing output. Display names do
 * not participate; detached shmem mounts and unlinked inodes remain valid.
 */
int proc_fd_get_path(struct task *target,int fd,struct vfs_path *out)
{
    if(!out)return -RELIEFOS_EINVAL;
    *out=(struct vfs_path){0};
    if(!target)return -RELIEFOS_ENOENT;
    if(!proc_stat_mm_visible(sched_current_task(),target))return -RELIEFOS_EACCES;
    struct task_file *file=task_file_for_fd(target,fd);
    const struct vfs_path *path=file ? &file->path_ref : NULL;
    if(!file) {
        struct task_pty_fd *endpoint=task_pty_fd_for_fd(target,fd);
        if(endpoint && endpoint->description)path=&endpoint->description->path_ref;
    }
    if(!path || !path->mount)return -RELIEFOS_ENOENT;
    vfs_path_get(path,out);return 0;
}

/** @brief Match one of the per-task namespace magic links. */
static bool proc_namespace_link(const char *file)
{
    return proc_text_eq(file, "ns/mnt") || proc_text_eq(file, "ns/user") ||
           proc_text_eq(file, "ns/uts") || proc_text_eq(file, "ns/net") ||
           proc_text_eq(file, "ns/pid") || proc_text_eq(file, "ns/pid_for_children") ||
           proc_text_eq(file, "ns/ipc") || proc_text_eq(file, "ns/cgroup");
}

/** @brief Retain the proc key's PID identity and classify exact magic links.
 * @param name Intrinsic proc key. @param out Receives the owned identity, if any.
 * @param magic True for a link followed by object identity rather than text.
 * @return Zero or negative errno. Reused PIDs cannot retarget a retained key.
 */
int proc_mount_node_identity_ns(const char *name,struct task_identity **out,bool *magic,
                               const struct pid_namespace *pid_ns)
{
    if(!out || !magic)return -RELIEFOS_EINVAL;
    *out=NULL;*magic=false;
    /* These links resolve for the caller, not for the task that first looked
     * up a cached proc inode. Numeric and resolved thread paths stay pinned. */
    if (proc_text_eq(name, "/proc/self") || proc_text_eq(name, "/proc/thread-self")) return 0;
    const char *file=NULL;uint32_t pid=0;
    int kind=proc_path_kind(name,&file,&pid,pid_ns);
    if(kind!=2 && !(kind==3 && file))return 0;
    struct task *task=kind==3 ? sched_current_task() : sched_find(pid);
    int rc=sched_task_identity_get(task,out);
    if(rc)return rc==-ESRCH ? -RELIEFOS_ENOENT : rc;
    *magic = file && (proc_fd_number(file) >= 0 || proc_text_eq(file, "cwd") ||
                     proc_text_eq(file, "root") || proc_text_eq(file, "exe") ||
                     proc_namespace_link(file));
    return 0;
}
int proc_mount_node_identity(const char *name,struct task_identity **out,bool *magic)
{
    return proc_mount_node_identity_ns(name,out,magic,proc_current_pid_namespace());
}

/** @brief Read metadata for a proc FD whose live object has no retained path.
 * @param name Stable intrinsic proc inode key. @param out Caller-owned result.
 * @return Zero or negative errno; path-backed targets use normal VFS following.
 * Authorizes before inspecting descriptors, under execution ownership. Pathless
 * stat is synchronous and does not retain/replay a diagnostic link label.
 */
int proc_mount_magic_stat_ns(const char *name,struct linux_stat_abi *out,
                             const struct pid_namespace *pid_ns)
{
    const char *file_name=NULL;uint32_t pid=0;
    int kind=proc_path_kind(name,&file_name,&pid,pid_ns);
    if((kind!=2 && kind!=3) || !file_name)return -RELIEFOS_EOPNOTSUPP;
    int fd=proc_fd_number(file_name);
    if(fd<0)return -RELIEFOS_EOPNOTSUPP;
    struct task *task=kind==3 ? sched_current_task() : sched_find(pid);
    if(!task)return -RELIEFOS_ENOENT;
    if(!proc_stat_mm_visible(sched_current_task(),task))return -RELIEFOS_EACCES;
    struct task_file *file=task_file_for_fd(task,fd);
    if(file && file->path_ref.mount)return -RELIEFOS_EOPNOTSUPP;
    struct task_pty_fd *endpoint=task_pty_fd_for_fd(task,fd);
    if(endpoint && endpoint->description && endpoint->description->path_ref.mount)
        return -RELIEFOS_EOPNOTSUPP;
    int rc=linux_stat_from_fd(task,fd,true,out);
    return rc==-RELIEFOS_EBADF ? -RELIEFOS_ENOENT : rc;
}
int proc_mount_magic_stat(const char *name,struct linux_stat_abi *out)
{
    return proc_mount_magic_stat_ns(name,out,proc_current_pid_namespace());
}

/** @brief Follow an authorized proc magic link to an owned object path.
 * @param name Live intrinsic proc key, already checked against its retained PID.
 * @param out Receives one owned path; empty on failure.
 * @return Zero or negative errno. A namespace link captures the target's
 * current namespace. The proc link retains the task's PID identity.
 */
int proc_mount_magic_target_ns(const char *name,struct vfs_path *out,
                               const struct pid_namespace *pid_ns)
{
    if(!out)return -RELIEFOS_EINVAL;
    *out=(struct vfs_path){0};
    const char *file=NULL;uint32_t pid=0;int kind=proc_path_kind(name,&file,&pid,pid_ns);
    if((kind!=2 && kind!=3) || !file)return -RELIEFOS_EINVAL;
    struct task *task=kind==3 ? sched_current_task() : sched_find(pid);
    if(!task)return -RELIEFOS_ENOENT;
    int fd=proc_fd_number(file);if(fd>=0)return proc_fd_get_path(task,fd,out);
    if(!proc_stat_mm_visible(sched_current_task(),task))return -RELIEFOS_EACCES;
    if (proc_text_eq(file, "ns/mnt")) return nsfs_create_path(sched_task_namespace(task), out);
    if (proc_text_eq(file, "ns/user")) return nsfs_create_user_path(task->user_ns, out);
    if (proc_text_eq(file, "ns/uts")) return nsfs_create_uts_path(task->uts_ns, out);
    if (proc_text_eq(file, "ns/net")) return nsfs_create_net_path(task->net_ns, out);
    if (proc_text_eq(file, "ns/ipc"))
        return (task->flags & TASK_FLAG_RESOURCES_RELEASED) ? -RELIEFOS_ENOENT :
            nsfs_create_ipc_path(task->ipc_ns, out);
    if (proc_text_eq(file, "ns/cgroup"))
        return (task->flags & TASK_FLAG_RESOURCES_RELEASED) ? -RELIEFOS_ENOENT :
            nsfs_create_cgroup_path(task->cgroup_ns, out);
    if (proc_text_eq(file, "ns/pid")) return nsfs_create_pid_path(task->pid_ns, out);
    if (proc_text_eq(file, "ns/pid_for_children"))
        return nsfs_create_pid_path(task->pid_ns_for_children, out);
    struct task_fs_paths *paths=sched_task_paths(task);
    if(proc_text_eq(file,"cwd"))vfs_path_get(&paths->cwd,out);
    else if(proc_text_eq(file,"root"))vfs_path_get(&paths->root,out);
    else if(proc_text_eq(file,"exe"))vfs_path_get(&sched_task_mm(task)->executable_path,out);
    else return -RELIEFOS_EINVAL;
    return out->mount ? 0 : -RELIEFOS_ENOENT;
}
int proc_mount_magic_target(const char *name,struct vfs_path *out)
{
    return proc_mount_magic_target_ns(name,out,proc_current_pid_namespace());
}
/** @brief Emit Linux's ordered 52 stat fields using available task accounting.
 * Legacy private uid/role fields belong in status rather than Linux stat positions.
 * @param task Borrowed live target. @param s Required output stream.
 * @param process Sum CPU times across the group; false selects a thread.
 * Controlling devpts terminals encode their instance-local public number.
 * Virtual size and the saved entry SP come from the shared address space.
 * Execution ownership protects task/VMA metadata; CPU counters use their lock.
 */
static void proc_task_stat(struct task *task, struct text_stream *s, bool process,
                           const struct pid_namespace *pid_ns)
{
    uint64_t values[53] = {0};
    struct task_address_space_state *mm = sched_task_mm(task);
    uint32_t threads = 0;
    struct task *other;
    for (uint32_t i = 0; (other = sched_task_at(i)); ++i) {
        if (other->pid && sched_task_tgid(other) == sched_task_tgid(task)) {
            ++threads;
        }
    }
    uint32_t foreground = 0;
    if (task->controlling_pty_id && pty_get_foreground_pgid(task->controlling_pty_id, &foreground) == 0) {
        uint32_t vt = pty_vt_number(task->controlling_pty_id);
        uint32_t number = pty_number(task->controlling_pty_id);
        values[7] = vt ? (4u << 8) | vt : (136u << 8) |
            (number & 255u) | ((uint64_t)(number & ~255u) << 12);
    }
    values[4] = pid_namespace_parent_nr(task,pid_ns);
    values[5] = pid_namespace_group_nr(pid_ns,task->process_group);
    values[6] = pid_namespace_group_nr(pid_ns,task->process_session);
    values[8] = values[7] ? pid_namespace_group_nr(pid_ns,foreground) : (uint64_t)-1;
    sched_task_cpu_times(task, process, &values[14], &values[15]);
    values[18] = 20 + task->priority;
    values[19] = task->priority;
    values[20] = threads;
    values[22] = task->start_uptime_ms / 10;
    values[23] = proc_task_virtual_bytes(task);
    values[24] = address_space_user_resident_kib(&mm->as) / 4;
    values[25] = UINT64_MAX;
    values[28] = mm->initial_stack_pointer;
    values[31] = sched_task_pending(task) & 0x7fffffff;
    values[32] = task->blocked_signals & 0x7fffffff;
    values[38] = task->parent_exit_signal;
    values[39] = task->last_cpu;
    values[41] = task->sched_policy;
    values[47] = mm->program_break_base;
    values[48] = mm->arg_start;
    values[49] = mm->arg_end;
    values[50] = mm->env_start;
    values[51] = mm->env_end;
    values[52] = task->state == TASK_EXITED
                     ? (task->exit_signal ? task->exit_signal & 0x7f : (task->exit_code & 0xff) << 8)
                     : 0;
    if (!proc_stat_mm_visible(sched_current_task(), task)) {
        values[28] = 0;
        for (uint32_t field = 45; field <= 52; ++field)
            values[field] = 0;
    }
    text_unsigned(s, pid_namespace_task_nr(task, pid_ns));
    text_string(s, " (");
    const char *name = task->name ? task->name : "?";
    uint32_t length = 0;
    while (name[length] && length < 15)
        ++length;
    text_bytes(s, name, length);
    text_string(s, ") ");
    char state = proc_state(task);
    text_bytes(s, &state, 1);
    for (uint32_t field = 4; field <= 52; ++field) {
        text_string(s, " ");
        if (field == 8 || field == 18 || field == 19)
            text_signed(s, (int64_t)values[field]);
        else
            text_unsigned(s, values[field]);
    }
    text_string(s, "\n");
}

/** @brief Look up proc node types without following the last symbolic link.
 * @param path Borrowed absolute intrinsic pathname, NULL is rejected.
 * @param out Optional caller-owned writable node metadata.
 * @return Zero or negative ENOENT. Execution-owned; no reference transfers.
 * Includes the unified cgroup membership file in process and thread views. */
/** @brief Resolve a proc key, including live per-task namespace entries.
 * @param path Required intrinsic absolute proc key.
 * @param out Optional destination for node metadata, without ownership.
 * @return Zero or negative errno; access to magic-link targets is checked
 * separately at follow/readlink time.
 */
int proc_lookup_ns(const char *path, struct storage_node *out,
                   const struct pid_namespace *pid_ns)
{
    int extra = proc_extra_kind_ns(path, pid_ns);
    if (extra) {
        if (out)
            *out = (struct storage_node){.type = extra == 2   ? RELIEFOS_FS_TYPE_DIR
                                                 : extra == 3 ? RELIEFOS_FS_TYPE_SYMLINK
                                                              : RELIEFOS_FS_TYPE_FILE,
                                         .flags = STORAGE_NODE_FLAG_PROC};
        return 0;
    }
    char content[PROCFS_CONTENT_MAX];
    if (path && !__builtin_strncmp(path,"/sys",4) && (!path[4] || path[4]=='/')) return sysfs_lookup(path,out);
    if (!path || (path[0] != '/' || path[1] != 'p' || path[2] != 'r' ||
                  path[3] != 'o' || path[4] != 'c' || (path[5] && path[5] != '/'))) return -2;
    if (proc_text_eq(path, "/proc/mounts")) {
        if (out) *out = (struct storage_node){.type = RELIEFOS_FS_TYPE_SYMLINK,
            .flags = STORAGE_NODE_FLAG_PROC, .size = 11};
        return 0;
    }
    if (proc_text_eq(path, "/proc/kmsg")) {
        if (out) *out = (struct storage_node){.type = RELIEFOS_FS_TYPE_FILE,
            .flags = STORAGE_NODE_FLAG_PROC | STORAGE_NODE_FLAG_PROC_KMSG};
        return 0;
    }
#ifdef CONFIG_LOCK_STAT
    if (proc_text_eq(path, "/proc/reliefnt/lock_stats")) {
        if (out) *out = (struct storage_node){.type = RELIEFOS_FS_TYPE_FILE, .flags = STORAGE_NODE_FLAG_PROC};
        return 0;
    }
#endif
    if (proc_text_eq(path, "/proc") || proc_text_eq(path, "/proc/sys") ||
        proc_text_eq(path, "/proc/sys/kernel") || proc_text_eq(path, PROCFS_RANDOM_DIR) ||
        proc_text_eq(path, "/proc/asound")
#ifdef CONFIG_LOCK_STAT
        || proc_text_eq(path, "/proc/reliefnt")
#endif
       ) {
        if (out) {
            *out = (struct storage_node){
                .type = RELIEFOS_FS_TYPE_DIR,
                .flags = STORAGE_NODE_FLAG_PROC,
                .first_cluster = 0x50524f43u, /* PROC */
                .volume_id = 0,
                .size = 0,
            };
        }
        return 0;
    }
    {
        uint32_t ordinal;
        const char *leaf;
        if (proc_asound_card_path(path, &ordinal, &leaf) &&
            *leaf == 0 && proc_asound_card_exists(ordinal)) {
            if (out) *out = (struct storage_node){
                .type = RELIEFOS_FS_TYPE_DIR,
                .flags = STORAGE_NODE_FLAG_PROC,
                .first_cluster = 0x41534443u,
            };
            return 0;
        }
    }
#ifdef CONFIG_MODULES
    if(proc_text_eq(path,"/proc/modules")) {
        if(out) *out=(struct storage_node){.type=RELIEFOS_FS_TYPE_FILE,.flags=STORAGE_NODE_FLAG_PROC,
            .first_cluster=0x50524f43u,.size=0};
        return 0;
    }
#endif
    if (proc_memory_is_file(path) || proc_mount_view(path,NULL,pid_ns) ||
        proc_text_eq(path, PROCFS_BOOT_ID) || proc_text_eq(path, PROCFS_UUID) ||
        proc_text_eq(path,"/proc/cpuinfo")) {
        if (out) *out = (struct storage_node){
            .type = RELIEFOS_FS_TYPE_FILE, .flags = STORAGE_NODE_FLAG_PROC,
            .first_cluster = 0x50524f43u, .size = 0,
        };
        return 0;
    }
    if (printk_sysctl_key(path) != PRINTK_SYSCTL_NONE ||
        proc_text_eq(path, "/proc/cmdline") ||
        proc_text_eq(path, "/proc/uptime") ||
        proc_text_eq(path, "/proc/version") ||
        proc_text_eq(path, "/proc/filesystems") ||
        proc_text_eq(path, "/proc/asound/cards") ||
        proc_text_eq(path, "/proc/sys/kernel/hostname") ||
        proc_text_eq(path, "/proc/sys/kernel/domainname") ||
        proc_text_eq(path, "/proc/sys/kernel/ostype") ||
        proc_text_eq(path, "/proc/sys/kernel/osrelease") ||
        proc_text_eq(path, "/proc/sys/kernel/version") ||
        proc_text_eq(path, "/proc/sys/kernel/overflowuid") ||
        proc_text_eq(path, "/proc/sys/kernel/overflowgid")) {
        uint32_t len = 0;
        int ret = proc_fill_content(path, content, sizeof(content));
        if (ret < 0) return ret;
        while (content[len]) ++len;
        if (out) {
            *out = (struct storage_node){
                .type = RELIEFOS_FS_TYPE_FILE,
                .flags = STORAGE_NODE_FLAG_PROC,
                .first_cluster = 0x50524f43u,
                .volume_id = 0,
                .size = 0,
            };
        }
        return 0;
    }
    {
        const char *file = 0;
        uint32_t pid = 0;
        int kind = proc_path_kind(path, &file, &pid, pid_ns);
        if ((kind == 2 || kind == 3) &&
            (proc_text_eq(file, "ns") || proc_namespace_link(file))) {
            if (!(kind == 3 ? sched_current_task() : sched_find(pid))) return -RELIEFOS_ENOENT;
            if (out) *out = (struct storage_node){.flags = STORAGE_NODE_FLAG_PROC,
                .type = proc_text_eq(file, "ns") ? RELIEFOS_FS_TYPE_DIR : RELIEFOS_FS_TYPE_SYMLINK};
            return 0;
        }
        if ((kind == 2 || kind == 3) && file && proc_text_eq(file, "fd")) {
            struct task *task = kind == 3 ? sched_current_task() : sched_find(pid);
            if (!task) return -RELIEFOS_ENOENT;
            if (out) *out = (struct storage_node){.type = RELIEFOS_FS_TYPE_DIR,
                .flags = STORAGE_NODE_FLAG_PROC};
            return 0;
        }
        if ((kind == 2 || kind == 3) && proc_fd_number(file) >= 0) {
            struct task *task = kind == 3 ? sched_current_task() : sched_find(pid);
            if (!task) return -RELIEFOS_ENOENT;
            if (!proc_stat_mm_visible(sched_current_task(), task)) return -RELIEFOS_EACCES;
            int fd = proc_fd_number(file);
            const struct task_pty_fd *pty = task_pty_fd_for_fd(task, fd);
            /* Descriptor presence is independent of its printable link target.
             * Anonymous pipe/event descriptors must remain visible to getdents
             * so fork/exec clients can close all inherited descriptors. */
            if (!task_file_for_fd(task, fd) && !(pty && pty->pty_id && pty->endpoint))
                return -RELIEFOS_ENOENT;
            if (out) *out = (struct storage_node){.type = RELIEFOS_FS_TYPE_SYMLINK,
                .flags = STORAGE_NODE_FLAG_PROC};
            return 0;
        }
        if ((kind == 2 || kind == 3) && file &&
            (proc_text_eq(file, "exe") || proc_text_eq(file, "cwd") || proc_text_eq(file, "root"))) {
            if (kind == 3) pid = sched_current_pid();
            if (!pid || !sched_find(pid)) return -2;
            if (out) *out = (struct storage_node){.type = RELIEFOS_FS_TYPE_SYMLINK,
                .flags = STORAGE_NODE_FLAG_PROC};
            return 0;
        }
        if ((kind == 2 || kind == 3) && !file) {
            if (kind == 3) pid = sched_current_pid();
            if (!pid || !sched_find(pid)) return -2;
            if (out) *out = (struct storage_node){
                .type = kind == 3 ? RELIEFOS_FS_TYPE_SYMLINK : RELIEFOS_FS_TYPE_DIR,
                .flags = STORAGE_NODE_FLAG_PROC,
                .first_cluster = 0x50524f43u,
            };
            return 0;
        }
        if ((kind == 2 || kind == 3) && file &&
            (proc_text_eq(file, "stat") || proc_text_eq(file, "comm") || proc_text_eq(file, "cmdline") || proc_text_eq(file, "environ") || proc_text_eq(file, "status") ||
             proc_text_eq(file, "oom_score") || proc_text_eq(file, "oom_score_adj") ||
             proc_text_eq(file, "uid_map") || proc_text_eq(file, "gid_map") || proc_text_eq(file, "setgroups") ||
             proc_text_eq(file, "cgroup"))) {
            if (kind == 2 && !sched_find(pid)) return -2;
            if (out) {
                *out = (struct storage_node){
                    .type = RELIEFOS_FS_TYPE_FILE,
                    .flags = STORAGE_NODE_FLAG_PROC,
                    .first_cluster = 0x50524f43u,
                    .volume_id = 0,
                    .size = 0,
                };
            }
            return 0;
        }
    }
    return -2;
}

/** @brief Read a bounded range from a current proc view.
 * @param path Borrowed resolved intrinsic pathname.
 * @param offset Byte offset, including positions past EOF.
 * @param buffer Writable validated destination, nullable for zero length.
 * @param length Maximum bytes to copy.
 * @param out_read Optional caller-owned writable actual byte count.
 * @return Zero or negative errno, preserving backend failures. Execution-owned;
 * retains no caller memory and live generated views can change between reads.
 * A cgroup membership record reflects a single locked ancestry snapshot;
 * boot_id remains fixed throughout the boot, whereas each in-range nonempty
 * random/uuid read generates a new UUID before slicing at the requested offset. */
int proc_read_ns(const char *path, uint64_t offset, void *buffer, uint32_t length,
                 uint32_t *out_read, const struct pid_namespace *pid_ns)
{
    if (out_read)
        *out_read = 0;
    if (!path || (!buffer && length))
        return -RELIEFOS_EINVAL;
    if (proc_text_eq(path, "/proc/kmsg")) return -ESPIPE;
    struct task *namespace_task = NULL;
    int namespace_kind = proc_userns_key(path, &namespace_task, pid_ns);
    if (namespace_kind) {
        if (!namespace_task || (namespace_task->flags & TASK_FLAG_RESOURCES_RELEASED)) return -ESRCH;
        struct user_namespace_file file;
        uint32_t ignored;
        int rc = user_namespace_file_open(namespace_task->user_ns, sched_current_task(),
                                           namespace_kind - 1, false, &file);
        if (!rc) rc = user_namespace_file_read(&file, offset, buffer, length,
                                               out_read ? out_read : &ignored);
        user_namespace_file_close(&file);
        return rc;
    }
    if (proc_text_eq(path, PROCFS_BOOT_ID))
        return proc_uuid_read(true, offset, buffer, length, out_read);
    if (proc_text_eq(path, PROCFS_UUID))
        return proc_uuid_read(false, offset, buffer, length, out_read);
    if (proc_extra_kind_ns(path, pid_ns) == 1) {
        struct text_stream stream = {.offset = offset, .buffer = buffer, .capacity = length};
        int rc = proc_extra_emit_ns(path, &stream, pid_ns);
        if (!rc && out_read)
            *out_read = stream.written;
        return rc;
    }
    if (path && !__builtin_strncmp(path,"/sys",4) && (!path[4] || path[4]=='/')) return sysfs_read(path,offset,buffer,length,out_read);
#ifdef CONFIG_LOCK_STAT
    if (proc_text_eq(path, "/proc/reliefnt/lock_stats")) {
        uint32_t ignored;
        return lock_profile_read(offset, buffer, length, out_read ? out_read : &ignored);
    }
#endif
#ifdef CONFIG_MODULES
    if(proc_text_eq(path,"/proc/modules")) return module_proc_read(offset,buffer,length,out_read);
#endif
    if (proc_text_eq(path,"/proc/cpuinfo")) return cpu_inventory_read(offset,buffer,length,out_read);
    if (out_read) *out_read = 0;
    if (!buffer && length) return -22;
    if (proc_memory_is_file(path)) {
        void *view = NULL; uint32_t ignored = 0;
        int rc = proc_memory_open(path, &view);
        if (!rc) rc = proc_memory_read(view, offset, buffer, length, out_read ? out_read : &ignored);
        proc_memory_close(view); return rc;
    }
    const char *file=0; uint32_t pid=0; int kind=proc_path_kind(path,&file,&pid,pid_ns);
    if(kind==3) pid=sched_current_pid();
    if ((kind == 2 || kind == 3) && file && proc_text_eq(file,"cgroup")) {
        const struct task *task=sched_find(pid);
        if (!pid || !task || task->kind != TASK_KIND_USER) return -ENOENT;
        struct text_stream stream={.offset=offset,.buffer=buffer,.capacity=length};
        if (cgroup2_proc_emit) {
            int rc = cgroup2_proc_emit(task, &stream);
            if (rc) return rc;
        }
        else text_string(&stream,"0::/\n");
        if(out_read)*out_read=stream.written;
        return 0;
    }
    if ((kind == 2 || kind == 3) && file &&
        (proc_text_eq(file,"oom_score") || proc_text_eq(file,"oom_score_adj"))) {
        struct task *task=sched_find(pid);
        if (!task || task->kind != TASK_KIND_USER || !task->pid ||
            (task->flags & TASK_FLAG_RESOURCES_RELEASED)) return -ESRCH;
        int value;
        if (proc_text_eq(file,"oom_score")) {
            value=oom_proc_score_for_task(task); if (value < 0) return value;
        } else sched_oom_policy_get(task,&value,NULL);
        struct text_stream stream={.offset=offset,.buffer=buffer,.capacity=length};
        text_signed(&stream,value); text_string(&stream,"\n");
        if(out_read)*out_read=stream.written; return 0;
    }
    if((kind==2 || kind==3) && file && (proc_text_eq(file,"cmdline") || proc_text_eq(file,"environ") || proc_text_eq(file,"stat") || proc_text_eq(file,"comm"))) {
        struct task *task=sched_find(pid); if(!task) return -2;
        struct text_stream stream={.offset=offset,.buffer=buffer,.capacity=length};
        int ret=0;
        if(proc_text_eq(file,"environ")) {
            if (!proc_stat_mm_visible(sched_current_task(), task)) return -RELIEFOS_EACCES;
            ret=proc_mm_strings(task,&stream,true);
        }
        else if(proc_text_eq(file,"cmdline")) ret=proc_mm_strings(task,&stream,false);
        else if (proc_text_eq(file, "stat"))
            proc_task_stat(task, &stream,
                           sched_task_tgid(task) == task->pid && !proc_thread_path(path),
                           pid_ns);
        else { const char *name=task->name?task->name:"?"; uint32_t n=0; while(name[n] && n<15) ++n;
            text_bytes(&stream,name,n); text_string(&stream,"\n"); }
        if (out_read) *out_read = stream.written;
        return ret;
    }
    struct task *mount_task=NULL;
    int view=proc_mount_view(path,&mount_task,pid_ns);
    if(view) {
        const struct task_fs_paths *paths=sched_task_paths(mount_task);
        if(!paths->ns || !vfs_path_node(&paths->root))return -RELIEFOS_ENOENT;
        return vfs_read_mount_table(paths->ns,&paths->root,view==2,offset,buffer,length,out_read);
    }
    char content[PROCFS_CONTENT_MAX];
    uint32_t len = 0;
    int ret = proc_fill_content(path, content, sizeof(content));
    if (ret < 0) return ret;
    while (content[len]) ++len;
    if (offset >= len) {
        if (out_read) *out_read = 0;
        return 0;
    }
    if (length > len - offset) length = (uint32_t)(len - offset);
    for (uint32_t i = 0; i < length; ++i) {
        ((uint8_t *)buffer)[i] = (uint8_t)content[offset + i];
    }
    if (out_read) *out_read = length;
    return 0;
}

int proc_read(const char *path, uint64_t offset, void *buffer, uint32_t length,
              uint32_t *out_read)
{
    return proc_read_ns(path, offset, buffer, length, out_read,
                        proc_current_pid_namespace());
}

/** @brief Read a proc link with truncation and no terminating NUL.
 * @param path Absolute kernel pathname whose final component is not followed.
 * @param buffer Kernel destination.
 * @param capacity Nonzero destination capacity.
 * @return Copied byte count, EINVAL for non-links, ENOENT, or EACCES on cross-task denial.
 */
/** @brief Read the visible label of a proc link without opening its target.
 * @param path Intrinsic proc key subject to caller credential checks.
 * @param buffer Required output; no terminating NUL is part of the result.
 * @param capacity Maximum output bytes.
 * @return Bytes written or negative errno. Namespace labels reflect the live
 * target's current mount graph without taking an open handle reference.
 */
int proc_readlink_ns(const char *path, char *buffer, uint32_t capacity,
                     const struct pid_namespace *pid_ns)
{
    const char *file = NULL;
    uint32_t pid = 0;
    struct task *caller = sched_current_task();
    struct task *task;
    uint32_t length = 0;
    if (!path || !buffer || !capacity) return -RELIEFOS_EINVAL;
    if (!__builtin_strncmp(path,"/sys",4) && (!path[4] || path[4]=='/')) return sysfs_readlink(path,buffer,capacity);
    if (proc_text_eq(path, "/proc/mounts")) {
        const char *target = "self/mounts";
        length = capacity < 11 ? capacity : 11;
        for (uint32_t i = 0; i < length; ++i) buffer[i] = target[i];
        return (int)length;
    }
    if (proc_text_eq(path, "/proc/self") || proc_text_eq(path, "/proc/thread-self")) {
        if (!caller)
            return -RELIEFOS_ENOENT;
        struct text_stream stream = {.buffer = buffer, .capacity = capacity};
        text_unsigned(&stream, pid_namespace_tgid_nr(caller, pid_ns));
        if (proc_text_eq(path, "/proc/thread-self")) {
            text_string(&stream, "/task/");
            text_unsigned(&stream, pid_namespace_task_nr(caller, pid_ns));
        }
        return stream.written;
    }
    int kind = proc_path_kind(path, &file, &pid, pid_ns);
    if (kind != 2 && kind != 3) return -RELIEFOS_ENOENT;
    if (kind == 3 && !file) {
        char target[16] = {0};
        if (!caller) return -RELIEFOS_ENOENT;
        proc_append_u64(target, &length, sizeof(target),
                        pid_namespace_tgid_nr(caller, pid_ns));
        if (length > capacity) length = capacity;
        for (uint32_t i = 0; i < length; ++i) buffer[i] = target[i];
        return (int)length;
    }
    task = kind == 3 ? caller : sched_find(pid);
    if (!task) return -RELIEFOS_ENOENT;
    if (proc_namespace_link(file)) {
        if (!proc_stat_mm_visible(caller, task)) return -RELIEFOS_EACCES;
        if (proc_text_eq(file, "ns/user")) return nsfs_user_readlink(task->user_ns, buffer, capacity);
        if (proc_text_eq(file, "ns/uts")) return nsfs_uts_readlink(task->uts_ns, buffer, capacity);
        if (proc_text_eq(file, "ns/net")) return nsfs_net_readlink(task->net_ns, buffer, capacity);
        if (proc_text_eq(file, "ns/ipc"))
            return (task->flags & TASK_FLAG_RESOURCES_RELEASED) ? -RELIEFOS_ENOENT :
                nsfs_ipc_readlink(task->ipc_ns, buffer, capacity);
        if (proc_text_eq(file, "ns/cgroup"))
            return (task->flags & TASK_FLAG_RESOURCES_RELEASED) ? -RELIEFOS_ENOENT :
                nsfs_cgroup_readlink(task->cgroup_ns, buffer, capacity);
        if (proc_text_eq(file, "ns/pid")) return nsfs_pid_readlink(task->pid_ns, buffer, capacity);
        if (proc_text_eq(file, "ns/pid_for_children"))
            return nsfs_pid_readlink(task->pid_ns_for_children, buffer, capacity);
        return nsfs_readlink(sched_task_namespace(task), buffer, capacity);
    }
    if (!file || (!proc_text_eq(file, "exe") && !proc_text_eq(file, "cwd") && !proc_text_eq(file, "root") && proc_fd_number(file) < 0))
        return proc_lookup_ns(path, NULL, pid_ns) == 0 ? -RELIEFOS_EINVAL : -RELIEFOS_ENOENT;
    if (!proc_stat_mm_visible(caller,task)) return -RELIEFOS_EACCES;
    uint32_t text_capacity=VFS_PATH_MAX+sizeof(" (deleted)");
    char *text=kernel_malloc(text_capacity);if(!text)return -RELIEFOS_ENOMEM;
    int fd=proc_fd_number(file),rc;
    if(fd>=0)rc=proc_fd_target(task,fd,text,text_capacity);
    else {
        struct vfs_path object={0};rc=proc_mount_magic_target_ns(path,&object,pid_ns);
        if(!rc)rc=proc_object_target(&object,text,text_capacity);
        vfs_path_put(&object);
    }
    if(!rc) {
        size_t size=__builtin_strlen(text);if(size>capacity)size=capacity;
        __builtin_memcpy(buffer,text,size);rc=(int)size;
    }
    kernel_free(text);return rc;
}

int proc_readlink(const char *path, char *buffer, uint32_t capacity)
{
    return proc_readlink_ns(path, buffer, capacity, proc_current_pid_namespace());
}

/** @brief Enumerate generated proc entries using stable numeric process cookies.
 * @param path Borrowed intrinsic proc directory name.
 * @param offset Required in/out cookie, zero to rewind; process cookies outlive slot compaction.
 * @param entry Required writable record, assigned on success.
 * @return One entry, zero EOF, or negative errno. Caller serializes execution
 * and retains the provider; no scheduler lock spans a generated-file callback.
 * The process entries include unified cgroup membership.
 */
/** @brief Enumerate a proc directory, including its live mount and user scopes.
 * @param path Required intrinsic proc directory key.
 * @param offset Required in/out continuation cookie.
 * @param entry Required output for the next entry.
 * @return One for an entry, zero at end, or negative errno.
 */
int proc_readdir_ns(const char *path, uint64_t *offset, struct reliefos_dir_entry *entry,
                    const struct pid_namespace *pid_ns)
{
    uint32_t index;
    static const char *files[] = {"uptime",
                                  "meminfo",
                                  "version",
                                  "filesystems",
                                  "stat",
                                  "mounts",
                                  "self",
                                  "sys",
                                  "cpuinfo",
                                  "cmdline",
                                  "asound",
                                  "loadavg",
                                  "net",
                                  "partitions",
                                  "diskstats",
                                  "interrupts",
                                  "vmstat",
                                  "swaps",
                                  "thread-self",
                                  "kmsg"
#ifdef CONFIG_MODULES
                                  ,
                                  "modules"
#endif
#ifdef CONFIG_LOCK_STAT
                                  ,
                                  "reliefnt"
#endif
    };
    if (!path || !offset || !entry) return -22;
    int extra = proc_extra_readdir_ns(path, offset, entry, pid_ns);
    if (extra != -20)
        return extra;
    if (!__builtin_strncmp(path,"/sys",4) && (!path[4] || path[4]=='/')) return sysfs_readdir(path,offset,entry);
#ifdef CONFIG_LOCK_STAT
    if (proc_text_eq(path, "/proc/reliefnt")) {
        if (*offset) return 0;
        entry->type = RELIEFOS_FS_TYPE_FILE;
        proc_copy(entry->name, sizeof(entry->name), "lock_stats");
        *offset = 1;
        return 1;
    }
#endif
    if (proc_text_eq(path, PROCFS_RANDOM_DIR)) {
        if (*offset >= 2) return 0;
        *entry = (struct reliefos_dir_entry){.type = RELIEFOS_FS_TYPE_FILE};
        proc_copy(entry->name, sizeof(entry->name), *offset ? "uuid" : "boot_id");
        ++*offset;
        return 1;
    }
    if (proc_text_eq(path, "/proc/sys") || proc_text_eq(path, "/proc/sys/kernel")) {
        static const char *values[] = {"hostname", "domainname",  "ostype",      "osrelease",
                                       "version",  "overflowuid", "overflowgid", "pid_max", "random",
                                       "printk", "dmesg_restrict", "printk_devkmsg"
#ifdef CONFIG_SECCOMP_FILTER
                                      , "seccomp"
#endif
        };
        int parent = proc_text_eq(path, "/proc/sys");
        static const char *const directories[] = {"kernel", "fs", "net"};
        if (*offset >= (parent ? sizeof(directories) / sizeof(*directories) : sizeof(values) / sizeof(values[0])))
            return 0;
        const char *name = parent ? directories[*offset] : values[*offset];
        entry->type = parent || proc_text_eq(name, "seccomp") || proc_text_eq(name, "random")
            ? RELIEFOS_FS_TYPE_DIR : RELIEFOS_FS_TYPE_FILE;
        proc_copy(entry->name, sizeof(entry->name), name);
        ++*offset;
        return 1;
    }
    if (proc_text_eq(path, "/proc/asound")) {
        if (*offset == 0) {
            *offset = 1;
            entry->type = RELIEFOS_FS_TYPE_FILE;
            proc_copy(entry->name, sizeof(entry->name), "cards");
            return 1;
        }
        uint32_t ordinal = (uint32_t)(*offset - 1u);
        if (!proc_asound_card_exists(ordinal)) return 0;
        ++*offset;
        entry->type = RELIEFOS_FS_TYPE_DIR;
        proc_copy(entry->name, sizeof(entry->name), "card");
        uint32_t pos = 4;
        proc_append_u64(entry->name, &pos, sizeof(entry->name), ordinal);
        return 1;
    }
    {
        uint32_t ordinal;
        const char *leaf;
        if (proc_asound_card_path(path, &ordinal, &leaf) && *leaf == 0 &&
            proc_asound_card_exists(ordinal)) return 0;
    }
    if (!proc_text_eq(path, "/proc")) {
        const char *file = NULL;
        uint32_t pid;
        int kind = proc_path_kind(path, &file, &pid, pid_ns);
        if ((kind == 2 || kind == 3) && proc_text_eq(file, "ns")) {
            if (!sched_find(pid)) return -RELIEFOS_ENOENT;
            static const char *const namespaces[] = {"mnt", "user", "uts", "net", "pid",
                                                      "pid_for_children", "ipc", "cgroup"};
            if (*offset >= sizeof(namespaces) / sizeof(namespaces[0])) return 0;
            *entry = (struct reliefos_dir_entry){.type = RELIEFOS_FS_TYPE_SYMLINK};
            proc_copy(entry->name, sizeof(entry->name), namespaces[(*offset)++]);
            return 1;
        }
        if ((kind == 2 || kind == 3) && file && proc_text_eq(file, "fd")) {
            struct task *task = sched_find(pid);
            struct task *caller = sched_current_task();
            if (!task) return -RELIEFOS_ENOENT;
            if (!proc_stat_mm_visible(caller,task)) return -RELIEFOS_EACCES;
            uint64_t limit = (uint64_t)sched_task_file_capacity(task) + 3u;
            for (uint32_t i = 0; i < sched_task_pty_capacity(task); ++i) {
                const struct task_pty_fd *pty = sched_task_pty_at(task, i);
                if (pty && pty->used && pty->fd >= 0 && (uint64_t)pty->fd + 1u > limit)
                    limit = (uint64_t)pty->fd + 1u;
            }
            while (*offset < limit) {
                uint32_t fd = (uint32_t)(*offset)++;
                const struct task_pty_fd *pty=task_pty_fd_for_fd(task,(int)fd);
                if(!task_file_for_fd(task,(int)fd) && !(pty && pty->pty_id && pty->endpoint))continue;
                *entry = (struct reliefos_dir_entry){.type = RELIEFOS_FS_TYPE_SYMLINK};
                uint32_t pos = 0;
                proc_append_u64(entry->name, &pos, sizeof(entry->name), fd);
                return 1;
            }
            return 0;
        }
        if ((kind != 2 && kind != 3) || file) return -20;
        if (!sched_find(pid)) return -2;
        static const char *task_files[] = {"stat", "cmdline", "status",       "mounts", "mountinfo",
                                           "exe",  "cwd",     "root",         "comm",   "environ",
                                           "fd",   "task",    "fdinfo",       "limits", "statm",
                                           "maps", "smaps",   "smaps_rollup", "auxv",   "io",
                                           "oom_score", "oom_score_adj", "cgroup", "ns",
                                           "uid_map", "gid_map", "setgroups"};
        if (*offset == 11 && (proc_thread_path(path) || sched_task_tgid(sched_find(pid)) != pid ||
                              !__builtin_strncmp(path, "/proc/thread-self", 17)))
            ++*offset;
        if (*offset >= sizeof(task_files) / sizeof(task_files[0])) return 0;
        *entry = (struct reliefos_dir_entry){
            .type = (*offset == 10 || *offset == 11 || *offset == 12 ||
                     proc_text_eq(task_files[*offset], "ns")) ? RELIEFOS_FS_TYPE_DIR
                    : *offset >= 5 && *offset <= 7                    ? RELIEFOS_FS_TYPE_SYMLINK
                                                                      : RELIEFOS_FS_TYPE_FILE};
        proc_copy(entry->name, sizeof(entry->name), task_files[(*offset)++]);
        return 1;
    }
    if (*offset > UINT32_MAX) return 0;
    const uint64_t fixed_count=sizeof(files)/sizeof(files[0]);
    if (*offset < fixed_count) {
        index=(uint32_t)*offset;
        entry->type = proc_text_eq(files[index], "self") || proc_text_eq(files[index], "mounts") ||
                              proc_text_eq(files[index], "thread-self")
                          ? RELIEFOS_FS_TYPE_SYMLINK
                      : proc_text_eq(files[index], "sys") || proc_text_eq(files[index], "asound") ||
                              proc_text_eq(files[index], "net") ||
                              proc_text_eq(files[index], "reliefnt")
                          ? RELIEFOS_FS_TYPE_DIR
                          : RELIEFOS_FS_TYPE_FILE;
        proc_copy(entry->name, sizeof(entry->name), files[index]);
        *offset = index + 1u;
        return 1;
    }
    {
        uint64_t minimum=*offset-fixed_count;
        if(minimum>UINT32_MAX)return 0;
        struct task *task=NULL,*candidate;
        uint32_t task_pid=0;
        for(uint32_t slot=0;(candidate=sched_task_at(slot));++slot)
            if (candidate->pid && sched_task_tgid(candidate) == candidate->pid) {
                uint32_t visible_pid=pid_namespace_tgid_nr(candidate,pid_ns);
                if (visible_pid && visible_pid >= minimum && (!task || visible_pid < task_pid)) {
                    task = candidate;
                    task_pid = visible_pid;
                }
            }
        if(task) {
            *offset=fixed_count+(uint64_t)task_pid+1u;
            char name[16];
            uint32_t pos = 0;
            proc_copy(name, sizeof(name), "");
            proc_append_u64(name, &pos, sizeof(name), task_pid);
            entry->type = RELIEFOS_FS_TYPE_DIR;
            proc_copy(entry->name, sizeof(entry->name), name);
            return 1;
        }
    }
    return 0;
}

int proc_readdir(const char *path, uint64_t *offset, struct reliefos_dir_entry *entry)
{
    return proc_readdir_ns(path, offset, entry, proc_current_pid_namespace());
}

/** @brief Report synthetic proc metadata with per-task control ownership.
 * @param name Intrinsic key. @param node Retained generated inode.
 * @param value Required metadata output/proposal. @param write True for an
 * unsupported metadata mutation. @return Zero or negative errno. Execution
 * ownership pins the target; the pseudo provider validates its PID identity.
 */
int proc_control_permissions_ns(const char *name, const struct storage_node *node,
                             struct reliefos_permissions *value, bool write,
                             const struct pid_namespace *pid_ns)
{
#ifdef CONFIG_LOCK_STAT
    int rc = proc_lock_stats_permissions(name, node, value, write);
#else
    int rc = fs_virtual_permissions(name, node, value, write);
#endif
    if (rc || write) return rc;
    struct task *namespace_task = NULL;
    int namespace_kind = proc_userns_key(name, &namespace_task, pid_ns);
    if (namespace_kind) {
        if (!namespace_task || (namespace_task->flags & TASK_FLAG_RESOURCES_RELEASED)) return -ESRCH;
        value->mode = namespace_kind == USER_NAMESPACE_SETGROUPS + 1 ? 0600 : 0644;
        if (!sched_task_mm(namespace_task)->nondumpable) {
            value->uid = namespace_task->euid;
            value->gid = namespace_task->egid;
        }
    }
    if (node->flags & STORAGE_NODE_FLAG_PROC_KMSG) value->mode = 0400;
    if (proc_uts_key(name) || (proc_inotify_key && proc_inotify_key(name)) ||
        printk_sysctl_key(name) != PRINTK_SYSCTL_NONE) value->mode = 0644;
    if (proc_network_kind && proc_network_kind(name) == 1) value->mode = 0644;
    if (node->type == RELIEFOS_FS_TYPE_DIR || node->type == RELIEFOS_FS_TYPE_SYMLINK) {
        const char *leaf = NULL;
        struct task *owner = proc_view_task(name, &leaf, pid_ns);
        if (owner && (proc_text_eq(leaf, "ns") || proc_namespace_link(leaf))) {
            value->mode = node->type == RELIEFOS_FS_TYPE_DIR ? 0511 : 0777;
            if (!sched_task_mm(owner)->nondumpable) {
                value->uid = owner->euid;
                value->gid = owner->egid;
            }
        }
    }
    struct task *task = NULL; int which = proc_oom_key(name, &task, pid_ns);
    if (which) {
        if (!task || task->kind != TASK_KIND_USER || (task->flags & TASK_FLAG_RESOURCES_RELEASED))
            return -ESRCH;
        value->mode = which == 1 ? 0644 : 0444;
        if (!sched_task_mm(task)->nondumpable) { value->uid = task->euid; value->gid = task->egid; }
    }
    return 0;
}

int proc_control_permissions(const char *name, const struct storage_node *node,
                             struct reliefos_permissions *value, bool write)
{
    return proc_control_permissions_ns(name, node, value, write,
                                       proc_current_pid_namespace());
}

/** @copydoc proc_control_access */
int proc_control_access(const char *name,const struct task *task,uint32_t access)
{
    if (proc_network_access) {
        int rc = proc_network_access(name, task, access);
        if (rc != -EOPNOTSUPP) return rc;
    }
    if (!proc_uts_key(name) && printk_sysctl_key(name) == PRINTK_SYSCTL_NONE)
        return -EOPNOTSUPP;
    if (access & FS_ACCESS_EXEC) return -EACCES;
    if ((access & FS_ACCESS_WRITE) && (!task || task->euid)) return -EACCES;
    return 0;
}

/** @brief Test ASCII whitespace used by a stripped integer control.
 * @param c Input byte. @return True for the six standard whitespace bytes.
 */
static bool proc_integer_space(unsigned char c)
{ return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }

/** @brief Parse a stripped signed base-zero OOM adjustment.
 * @param buffer Validated bytes. @param length Count. @param out Value output.
 * @return Zero or -EINVAL; no input or output ownership is transferred.
 */
static int proc_oom_parse(const void *buffer, uint32_t length, int *out)
{
    if (!buffer || !out || !length || length > 64) return -EINVAL;
    const unsigned char *p = buffer; uint32_t first = 0, last = length;
    while (first < last && proc_integer_space(p[first])) ++first;
    while (last > first && proc_integer_space(p[last - 1])) --last;
    bool negative = false;
    if (first < last && (p[first] == '+' || p[first] == '-')) negative = p[first++] == '-';
    if (first == last) return -EINVAL;
    unsigned base = 10;
    if (p[first] == '0') {
        base = 8;
        if (first + 1 < last && (p[first + 1] == 'x' || p[first + 1] == 'X')) {
            base = 16; first += 2;
        }
    }
    if (first == last) return -EINVAL;
    unsigned value = 0;
    for (; first < last; ++first) {
        unsigned c = p[first], digit;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
        else return -EINVAL;
        if (digit >= base || value > (1000u - digit) / base) return -EINVAL;
        value = value * base + digit;
    }
    *out = negative ? -(int)value : (int)value; return 0;
}

/** @brief Recognize a live generated control committed by its write callback.
 * @param name Intrinsic key. @return True for namespace, UTS, OOM, inotify or lock controls.
 */
bool proc_control_immediate(const char *name)
{
    return proc_control_immediate_ns(name, proc_current_pid_namespace());
}

bool proc_control_immediate_ns(const char *name, const struct pid_namespace *pid_ns)
{
    if (proc_userns_key(name, NULL, pid_ns)) return true;
    if (proc_uts_key(name) || printk_sysctl_key(name) != PRINTK_SYSCTL_NONE) return true;
    if (proc_inotify_key && proc_inotify_key(name)) return true;
    if (proc_network_kind && proc_network_kind(name) == 1) return true;
    if (proc_oom_key(name, NULL, pid_ns) == 1) return true;
#ifdef CONFIG_LOCK_STAT
    if (proc_text_eq(name, "/proc/reliefnt/lock_stats")) return true;
#endif
    return false;
}

/** @brief Admit shell's zero truncate on an immediate control.
 * @param name Intrinsic live key. @param length Requested size.
 * @return Zero or negative errno. Normal VFS DAC and mount policy precede it.
 */
int proc_control_truncate_ns(const char *name, uint64_t length,
                             const struct pid_namespace *pid_ns)
{
    if (proc_userns_key(name, NULL, pid_ns)) return length ? -EINVAL : 0;
    if (proc_uts_key(name) || printk_sysctl_key(name) != PRINTK_SYSCTL_NONE)
        return length ? -EINVAL : 0;
    if (proc_inotify_key && proc_inotify_key(name)) return length ? -EINVAL : 0;
    if (proc_network_kind && proc_network_kind(name) == 1) return length ? -EINVAL : 0;
    if (proc_oom_key(name, NULL, pid_ns) == 1) return length ? -EINVAL : 0;
#ifdef CONFIG_LOCK_STAT
    return proc_lock_stats_truncate(name, length);
#else
    return -EROFS;
#endif
}

int proc_control_truncate(const char *name, uint64_t length)
{
    return proc_control_truncate_ns(name, length, proc_current_pid_namespace());
}

/** @brief Apply one authorized live proc control write.
 * @param name Intrinsic live key. @param offset File position, ignored for OOM.
 * @param buffer Validated bytes. @param length Exact byte count. @param written
 * Required output, cleared on failure. @return Zero or negative errno.
 * VFS DAC and PID identity precede this callback; OOM capability and inherited
 * minimum policy are checked by the producer under the sole outer writer.
 * UTS sysctls use global effective-root DAC on every write and select the
 * writer's live UTS scope. Namespace-local capabilities do not bypass this DAC.
 */
int proc_control_write_ns(const char *name, uint64_t offset, const void *buffer,
                       uint32_t length, uint32_t *written,
                       const struct pid_namespace *pid_ns)
{
    if (!written) return -EINVAL;
    *written = 0;
    enum printk_sysctl log_control = printk_sysctl_key(name);
    if (log_control != PRINTK_SYSCTL_NONE) {
        struct task *caller = sched_current_task();
        if (!caller || caller->euid) return -EACCES;
        if (log_control == PRINTK_SYSCTL_RESTRICT &&
            !task_ns_capable(caller, NULL, CAP_SYS_ADMIN)) return -EPERM;
        int rc = printk_sysctl_write(log_control, offset, buffer, length);
        if (!rc) *written = length;
        return rc;
    }
    int uts = proc_uts_key(name);
    if (uts) {
        struct task *caller = sched_current_task();
        if (!caller || caller->euid) return -EACCES;
        return linux_uts_write(buffer, length, offset, uts == 2, written);
    }
    if (proc_inotify_key && proc_inotify_key(name))
        return proc_inotify_write(name, offset, buffer, length, written);
    struct task *task = NULL;
    if (proc_oom_key(name, &task, pid_ns) == 1) {
        int value, rc = proc_oom_parse(buffer, length, &value);
        if (rc) return rc;
        if (!task || (task->flags & TASK_FLAG_RESOURCES_RELEASED)) return -ESRCH;
        rc = oom_adj_set(task, value, sched_current_task());
        if (!rc) *written = length;
        return rc;
    }
#ifdef CONFIG_LOCK_STAT
    return proc_lock_stats_write(name, offset, buffer, length, written);
#else
    (void)offset;
    return -EROFS;
#endif
}

int proc_control_write(const char *name, uint64_t offset, const void *buffer,
                       uint32_t length, uint32_t *written)
{
    return proc_control_write_ns(name, offset, buffer, length, written,
                                 proc_current_pid_namespace());
}

#ifdef CONFIG_LOCK_STAT
/** @brief Expose write mode only on the diagnostic control inode.
 * @param name Required borrowed intrinsic proc key.
 * @param node Required borrowed retained node.
 * @param value Required writable metadata or proposed value.
 * @param write True for a metadata mutation request.
 * @return Zero or negative errno; generated metadata cannot be changed.
 * Execution-owned context; no allocation or ownership transfer. */
int proc_lock_stats_permissions(const char *name, const struct storage_node *node,
                                struct reliefos_permissions *value, bool write)
{
    int rc = fs_virtual_permissions(name, node, value, write);
    if (!rc && !write && proc_text_eq(name, "/proc/reliefnt/lock_stats")) value->mode = 0644;
    return rc;
}

/** @brief Accept shell redirection's zero-size truncate without resetting data.
 * @param name Required borrowed intrinsic proc key.
 * @param length Requested file size, only zero is accepted.
 * @return Zero or negative errno; VFS enforces the live read-only mount.
 * The execution-owned caller needs initial user namespace CAP_SYS_ADMIN. */
int proc_lock_stats_truncate(const char *name, uint64_t length)
{
    if (!proc_text_eq(name, "/proc/reliefnt/lock_stats")) return -EROFS;
    struct task *task = sched_current_task();
    if (!task || !(task_initial_capabilities(task) & (1ULL << CAP_SYS_ADMIN))) return -EPERM;
    return length ? -EINVAL : 0;
}

/** @brief Accept one privileged whole-value diagnostic command at offset zero.
 * @param name Required borrowed intrinsic proc key.
 * @param offset File position, which must be zero.
 * @param buffer Required validated readable command bytes.
 * @param length Exact byte length including optional newline, at most six.
 * @param written Required writable byte count, zero on failure.
 * @return Zero or negative errno. Execution-owned task context; VFS checks
 * the live read-only mount and this callback checks initial user namespace CAP_SYS_ADMIN. */
int proc_lock_stats_write(const char *name, uint64_t offset, const void *buffer,
                          uint32_t length, uint32_t *written)
{
    if (!written) return -EINVAL;
    *written = 0;
    if (!proc_text_eq(name, "/proc/reliefnt/lock_stats")) return -EROFS;
    struct task *task = sched_current_task();
    if (!task || !(task_initial_capabilities(task) & (1ULL << CAP_SYS_ADMIN))) return -EPERM;
    if (offset || !buffer || !length || length > 6) return -EINVAL;
    int rc = lock_profile_control(buffer, length);
    if (!rc) *written = length;
    return rc;
}
#endif

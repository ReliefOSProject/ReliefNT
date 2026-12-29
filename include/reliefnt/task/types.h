/* Private kernel task/resource layouts. No user ABI definitions. */
#ifndef RELIEFNT_TASK_TYPES_H
#define RELIEFNT_TASK_TYPES_H

#include <reliefnt/paging.h>
#include <reliefnt/signal.h>
#include <reliefnt/storage.h>
#include <reliefnt/blkdev.h>
#include <reliefnt/mount.h>
#include <reliefnt/trap.h>
#include <reliefnt/types.h>
#include <reliefnt/eevdf.h>
#include <reliefnt/pid_namespace.h>
#include <reliefnt/ipc_namespace.h>
#include <reliefnt/cgroup_namespace.h>
#include <reliefnt/heap.h>
#include <reliefos/auth_abi.h>
#include <reliefnt/elf.h>
#include <linux/fs.h>
#include <linux/resource.h>
#include <linux/time.h>
#include <linux/uio.h>
#include <linux/cred_types.h>
#include <linux/sem.h>

struct audio_file;
struct audio_control_file;
struct audio_oss_file;
struct audio_mixer_file;
struct drm_file;
struct drm_prime_file;
struct task_epoll_watch;
struct pid;
struct cgroup;
struct vfs_exec_source;
struct task_transfer_state;
struct seccomp_filter;
struct landlock_domain;
struct core_dump;

#define SCHED_TASK_NAME_LEN 32u
/* Initial task-table capacity; the scheduler grows beyond this value. */
#define SCHED_TASK_MAX 64u
#define SCHED_TASK_FILE_MAX 64u
/* Linux-compatible initial soft RLIMIT_NOFILE; never an enumeration ceiling. */
#define SCHED_TASK_NOFILE_DEFAULT 1024u
#define SCHED_NR_OPEN 1048576u
#define SCHED_TASK_STDIO_MAX 3u
/* An OFD diagnostic label must fit a NAME_MAX anonymous label plus slash,
 * deleted suffix and NUL. Object lookup/lifetime uses path_ref, not this text. */
#define SCHED_TASK_FILE_PATH_LEN ((RELIEFOS_FS_PATH_LEN > VFS_NAME_MAX + sizeof("/ (deleted)")) ? \
    RELIEFOS_FS_PATH_LEN : VFS_NAME_MAX + sizeof("/ (deleted)"))
/* Linux MAX_ARG_STRINGS / MAX_ARG_STRLEN; the total budget follows RLIMIT_STACK. */
#define SCHED_EXEC_ARG_MAX 0x7fffffffu
#define SCHED_EXEC_ENV_MAX 0x7fffffffu
#define SCHED_EXEC_STR_MAX (32u * 4096u)
#define SCHED_EXEC_DATA_MAX (6u * 1024u * 1024u)

/**
 * @brief Compute Linux's max(128 KiB, min(6 MiB, soft stack limit / 4)).
 * @param stack_limit Current soft RLIMIT_STACK, including RLIM_INFINITY.
 * @return Combined string and pointer budget in bytes.
 */
static inline uint32_t sched_exec_argument_limit(uint64_t stack_limit)
{
    uint64_t limit = stack_limit / 4;
    if (limit > SCHED_EXEC_DATA_MAX) limit = SCHED_EXEC_DATA_MAX;
    if (limit < SCHED_EXEC_STR_MAX) limit = SCHED_EXEC_STR_MAX;
    return (uint32_t)limit;
}
#define SCHED_TASK_VMA_MAX 128u

#define TASK_VMA_FLAG_PRIVATE 0x00000001u
#define TASK_VMA_FLAG_ANON    0x00000002u
#define TASK_VMA_FLAG_FILE    0x00000004u
#define TASK_VMA_FLAG_LAZY    0x00000008u
#define TASK_VMA_FLAG_SHARED_FILE 0x00000010u
#define TASK_VMA_FLAG_DYNAMIC_LOAD 0x00000020u
#define TASK_VMA_FLAG_DEVICE  0x00000040u
#define TASK_VMA_FLAG_SHARED  0x00000080u
#define TASK_VMA_FLAG_LOCKED  0x00000100u
#define TASK_VMA_FLAG_MMAP    0x00000200u
#define TASK_VMA_FLAG_SYSV_SHM 0x00000400u
#define TASK_VMA_FLAG_VDSO    0x00000800u
#define TASK_VMA_FLAG_VVAR    0x00001000u
#define TASK_VMA_FLAG_LOCKONFAULT 0x00002000u
#define TASK_VMA_FLAG_DONTDUMP 0x00004000u

#define TASK_VMA_PROT_READ  0x1u
#define TASK_VMA_PROT_WRITE 0x2u
#define TASK_VMA_PROT_EXEC  0x4u

struct task_vma {
    uint32_t used;
    uint32_t prot;
    uint32_t max_prot;
    uint32_t flags;
    uint32_t reserved;
    uint64_t start;
    uint64_t end;
    uint64_t file_offset;
    uint64_t file_limit;
    /* First physical page of device-backed mappings (shmem, framebuffer, provider);
     * zero for ordinary file and anonymous mappings. */
    uint64_t device_physical;
    struct storage_node file_node;
    struct storage_inode_ref *inode;
    struct device_mapping *device_mapping;
    /* Every regular-file VMA retains its source OFD, including writable
     * access and seal/owner state after fd close. Device providers retain their
     * own backing/OFD through device_mapping instead. */
    struct task_file *mapping_file;
    /* ELF LOAD VMAs share an immutable provider/deny-write source. mmap uses
     * its canonical OFD above; neither source is a diagnostic pathname. */
    struct vfs_exec_source *exec_source;
    struct sysv_shm_attachment *sysv_shm_attachment;
    uint64_t device_map_offset;
    void *device_private_data;
};

struct task_file {
    struct task_file *description;
    uint32_t references;
    uint32_t used;
    uint32_t scm_references;
    uint32_t scm_gc_seen;
    bool proc_counted;
    uint64_t socket_ino; /* Numeric socket identity, never a pointer. */
    uint64_t socket_cookie; /* Lazily assigned SO_COOKIE on the canonical OFD. */
    struct reliefos_permissions socket_permissions; /* Anonymous inode; not the bind path. */
    struct linux_timespec socket_ctime;
    uint32_t flags;
    uint32_t fd_flags;
    uint32_t flock_type;
    uint64_t record_lock_owner; /* Stable OFD lock serial, preserved on promotion. */
    uint32_t kind;
    /* Captured OFD rights survive dup/fork and SCM_RIGHTS transfer. */
    uint64_t landlock_denied;
    uint32_t io_owner;
    /* Epoll watches borrow this stable OFD identity and detach before final free. */
    struct task_epoll_watch *epoll_watches;
    struct storage_node node;
    struct storage_inode_ref *inode;
    /* Canonical OFD owns one mount/dentry pair, independent of its display name. */
    struct vfs_path path_ref;
    struct block_device_ref block_ref; /* Canonical OFD owns exact native device/code. */
    struct vfs_open_file *provider_file; /* Optional state shared by this canonical OFD. */
    struct character_file *character_file; /* Exact character provider owned once per canonical OFD. */
#ifdef CONFIG_FUSE_FS
    struct fuse_connection *fuse_connection; /* Owned by an open /dev/fuse description. */
#endif
    bool inode_write_access; /* One writable lease per canonical OFD. */
    bool mount_write_access; /* Writer charge against path_ref's attachment. */
    bool notify_open; /* OPEN was published for this OFD; emit CLOSE only once. */
    struct file filp;
    struct inode file_inode;
    uint64_t aux;
    /* Per-descriptor device state; currently the evdev EVIOCGRAB token. */
    uint64_t aux2;
    uint64_t eventfd_read_generation;
    uint64_t eventfd_write_generation;
    /* Standard PCM device state owned by the open file description. */
    struct audio_file *audio_file;
    /* ALSA control state owned by the open file description. */
    struct audio_control_file *audio_control_file;
    /* OSS /dev/dsp state owned by the open file description. */
    struct audio_oss_file *audio_oss_file;
    /* OSS /dev/mixer state owned by the open file description. */
    struct audio_mixer_file *audio_mixer_file;
    /* ALSA /dev/snd/timer state owned by the open file description. */
    struct audio_timer_file *audio_timer_file;
    /* DRM primary-node state owned by the open file description. */
    struct drm_file *drm_file;
    /* Same-device PRIME buffer metadata owned by the file description. */
    struct drm_prime_file *drm_prime_file;
    uint64_t drm_prime_ino;
    uint64_t drm_prime_size;
    uint32_t drm_prime_uid;
    uint32_t drm_prime_gid;
    const uint64_t *input_epoch; /* Core-owned, stable across hot removal. */
    uint64_t input_generation;
    uint32_t input_vt; /* evdev graphical-VT filter, zero for the raw stream. */
    uint8_t input_vt_manual; /* EVIOCSVT explicitly selected the filter mode. */
    bool input_revoked; /* EVIOCREVOKE applies to the canonical OFD. */
    bool input_revoked_readable; /* Input queued at the time of revocation. */
    struct storage_read_cursor read_cursor;
    char path[SCHED_TASK_FILE_PATH_LEN];
};

#define TASK_FILE_KIND_SIGNALFD 1u
#define TASK_FILE_KIND_DRM_PRIME 4u
#define TASK_FILE_KIND_INOTIFY 5u
#define TASK_FILE_KIND_DRM_SYNC 6u /* aux: OFD-owned Linux sync_file. */
#define TASK_FILE_KIND_PIDFD 7u   /* aux: owned task_identity, aux2: identity inode. */
#define TASK_FILE_KIND_FS_CONTEXT 8u /* aux: OFD-owned filesystem configuration. */
#define TASK_FILE_KIND_LANDLOCK 9u /* aux: OFD-owned mutable Landlock ruleset. */

static inline struct task_file *task_file_description(struct task_file *file)
{
    return file && file->description ? file->description : file;
}

#define TASK_FILE_FLAG_PIPE       0x80000000u
#define TASK_FILE_FLAG_PIPE_WRITE 0x40000000u
#define TASK_FILE_FLAG_DEV_NULL   0x20000000u
#define TASK_FILE_FLAG_DEV_NODE   0x10000000u
#define TASK_FILE_FLAG_DEV_BLOCK  0x02000000u
#define TASK_FILE_FLAG_SOCKET     0x08000000u
#define TASK_FILE_FLAG_SOCKET_UNIX 0x04000000u
#define TASK_FILE_FLAG_DEV_SHM    0x01000000u
#define TASK_FILE_FLAG_SOCKET_INET 0x00800000u
#define TASK_FILE_FLAG_EVENTFD     0x00000010u
#define TASK_FILE_FLAG_EPOLL       0x00200000u
/* Keep private kinds outside Linux O_SYNC (0x101000) and O_TMPFILE
 * (0x410000). User status flags remain intact for F_GETFL and I/O policy. */
#define TASK_FILE_FLAG_TIMERFD     0x00000008u
/* Linux FMODE_PATH: the descriptor came from open(O_PATH) and therefore only
 * holds a path reference.  The raw LINUX_O_PATH bit cannot remain in
 * file->flags because it is numerically identical to TASK_FILE_FLAG_EPOLL, so
 * the open path translates it into this private bit. */
#define TASK_FILE_FLAG_PATH        0x00000004u

/** @brief Return the sole backing description of a retained Linux file. */
static inline struct task_file *task_file_from_filp(struct file *filp)
{
    return (struct task_file *)((char *)filp - offsetof(struct task_file, filp));
}

/** @brief Translate native descriptor types to the Linux F_GETFL flags. */
static inline unsigned int task_file_status_flags(const struct task_file *file)
{
    if (file->flags & TASK_FILE_FLAG_PATH)
        return LINUX_O_PATH | (file->flags & (LINUX_O_DIRECTORY | LINUX_O_NOFOLLOW));
    unsigned int mask = LINUX_O_ACCMODE | LINUX_O_APPEND | LINUX_O_NONBLOCK |
        LINUX_O_SYNC | LINUX_O_LARGEFILE | LINUX_O_NOFOLLOW | LINUX_O_NOATIME | LINUX_O_TMPFILE;
    if ((file->flags & LINUX_O_TMPFILE) == LINUX_O_TMPFILE)
        mask |= LINUX_O_ASYNC | LINUX_O_DIRECT;
    if (file->kind == TASK_FILE_KIND_PIDFD)
        mask |= LINUX_O_EXCL; /* PIDFD_THREAD */
    return file->flags & mask;
}

/** @brief Initialize the stable Linux view only after promotion to a pinned OFD. */
static inline void task_file_init_filp(struct task_file *file)
{
    struct file *filp = &file->filp;
    filp->f_flags = task_file_status_flags(file);
    if (filp->f_inode)
        return;
    filp->f_inode = &file->file_inode;
    filp->f_mode = (file->flags & TASK_FILE_FLAG_PATH) ? FMODE_PATH :
        OPEN_FMODE(file->flags) | FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE;
}

struct task_pty_description {
    struct vfs_path path_ref;
    uint32_t references;
    uint32_t status_flags;
    uint32_t pty_id;
    uint32_t endpoint;
    /* Epoll watches borrow this stable PTY OFD identity until final release. */
    struct task_epoll_watch *epoll_watches;
};

/* Aliases of the standard streams for a process attached to a PTY. */
struct task_pty_fd {
    uint32_t used;
    int32_t fd;
    uint32_t stream;
    /* Descriptor flags: currently only FD_CLOEXEC. */
    uint32_t flags;
    /* Initial flags before promotion; shared flags live in description. */
    uint32_t status_flags;
    /* Unix98 PTY endpoints use an explicit session and direction. Legacy
     * aliases leave pty_id/endpoint zero and continue using stream. */
    uint32_t pty_id;
    uint32_t endpoint;
    struct task_pty_description *description;
};

#define TASK_PTY_ENDPOINT_MASTER 1u
#define TASK_PTY_ENDPOINT_SLAVE  2u

enum task_state {
    TASK_READY = 0,
    TASK_RUNNING = 1,
    TASK_BLOCKED = 2,
    TASK_EXITED = 3,
    /* A SIGSTOPped task keeps its address space and descriptors but is not
     * eligible for scheduling until SIGCONT makes it ready again. */
    TASK_STOPPED = 4,
};

enum task_kind {
    TASK_KIND_KERNEL = 0,
    TASK_KIND_USER = 1,
};

#define TASK_FLAG_SERVICE 0x00000001u
#define TASK_FLAG_STARTED 0x00000002u
#define TASK_FLAG_RESOURCES_RELEASED 0x00000004u
#define TASK_FLAG_ELEVATED_ADMIN 0x00000010u
#define TASK_FLAG_PENDING_LOAD 0x00000020u
/* Real fork children remain zombies until their parent calls waitpid. */
#define TASK_FLAG_WAITABLE_CHILD 0x00000040u
/* A wait4 caller has claimed this zombie and is releasing it outside the
 * scheduler lock.  It prevents a second waiter from recycling the same slot. */
#define TASK_FLAG_REAP_IN_PROGRESS 0x00000080u
#define TASK_FLAG_FORK_NOEXEC 0x00000100u
#define TASK_FLAG_ORPHAN_NOTIFY 0x00000200u
#define TASK_FLAG_PDEATH_NOTIFY 0x00000400u
/* Internal launch has a PID but is not published as a runnable cgroup member. */
#define TASK_FLAG_LAUNCH_PREPARING 0x00000800u

/* A stopped or continued child retains its task slot until its parent has
 * observed the state transition through waitpid. */
#define TASK_CHILD_EVENT_NONE      0x00000000u
#define TASK_CHILD_EVENT_STOPPED   0x00000001u
#define TASK_CHILD_EVENT_CONTINUED 0x00000002u

/* The task object is split into ownership domains. Anonymous compatibility
 * views preserve task->field while code migrates to named substructures. */
struct task_process_state {
    uint32_t pid;
    uint32_t parent_pid;
    uint32_t process_group;
    uint32_t process_session;
    char name_storage[SCHED_TASK_NAME_LEN];
    const char *name;
    uint64_t entry;
    uint64_t stack_top;
    uint64_t stack_low;
    uint64_t fs_base;
    uint64_t gs_base;
    uint64_t clear_child_tid;
    uint64_t wake_tick;
    uint64_t poll_deadline_ticks;
    uint64_t exit_code;
    enum task_state state;
    enum task_kind kind;
    uint32_t flags;
    uint64_t cpu_ticks;
    uint64_t cpu_user_ticks, cpu_system_ticks;
    int32_t priority;
    /* CPUs on which this task may execute. A zero mask is treated as all
     * discovered CPUs for compatibility with older task initializers. */
    uint64_t affinity_mask;
    uint32_t mlockall_flags;
    uint16_t gs_selector;
    /* Exec or ptrace set saved state that must not be overwritten by a capture. */
    bool gs_restore_pending;
};

struct task_address_space_state {
    struct address_space as;
    struct task_vma vmas[SCHED_TASK_VMA_MAX];
    struct task_vma *vma_extra;
    uint32_t vma_extra_count;
    uint32_t vma_extra_capacity;
    /* Linux brk(2) state belongs to the address space, shared by CLONE_VM. */
    uint64_t program_break_base;
    uint64_t program_break;
    uint64_t program_data_size;
    uint32_t references;
    uint64_t vma_lookup_hints; /**< Two cached slot indices, always checked against live bounds. */
    /* Virtual bounds of the implicit exec stack, shared by CLONE_VM. */
    uint64_t initial_stack_top;
    uint64_t initial_stack_low;
    uint64_t initial_stack_pointer; /* Entry SP, unchanged by stack growth or clone. */
    uint64_t arg_start, arg_end, env_start, env_end;
    /* Zero-initialized new/exec address spaces are dumpable by default. */
    bool nondumpable;
    struct storage_inode_ref *executable_inode;
    bool executable_denied_write;
    /* MM-owned executable identity. Diagnostic task.path never reopens it;
     * this path keeps the actual filesystem provider alive across rename. */
    struct vfs_path executable_path;
    /* Linux membarrier registration commands are process/MM scoped. */
    uint32_t membarrier_registrations;
    uint64_t saved_auxv[34];
    uint32_t saved_auxv_bytes;
};

struct task_fd_table_state {
    struct task_file files[SCHED_TASK_FILE_MAX];
    struct task_file stdio_files[SCHED_TASK_STDIO_MAX];
    /* Bits for closed implicit stdin/stdout/stderr descriptors. */
    uint32_t closed_stdio_mask;
    /* Bits for implicit stdio descriptors marked close-on-exec by
     * close_range(CLOSE_RANGE_CLOEXEC). */
    uint32_t cloexec_stdio_mask;
    struct task_file *file_extra;
    uint32_t file_extra_count;
    uint32_t file_extra_capacity;
    /* PTY aliases are descriptor-indexed but stored separately because they
     * may have no task_file payload. The vector is owned by this fd table and
     * can move on growth; count is the scan bound, including empty slots. */
    struct task_pty_fd *pty_fds;
    uint32_t pty_fd_count;
    uint32_t pty_fd_capacity;
    uint32_t references;
    uint64_t lock_owner;
};

struct task_fs_paths {
    struct vfs_namespace *ns; /* Owned independently of root/cwd attachment membership. */
    struct vfs_path root,cwd;
};

struct task_fs_state {
    uint32_t umask;
    char cwd[RELIEFOS_FS_PATH_LEN];
    char root_dir[RELIEFOS_FS_PATH_LEN];
    struct task_fs_paths paths;
    uint32_t references;
};

struct task_sighand_state {
    struct kernel_signal_action actions[KERNEL_SIGNAL_ACTION_MAX];
    uint32_t references;
};

struct task_signal_state {
    uint64_t pending_signals;
    uint64_t blocked_signals;
    uint64_t sigsuspend_saved_mask;
    uint32_t sigsuspend_active;
    uint32_t child_event;
    uint32_t stop_signal;
    uint32_t exit_signal;
    uint32_t parent_exit_signal;
    uint32_t parent_exit_notified;
    /* Linux task_struct::pdeath_signal, plus the creating-thread link that
     * matches real_parent for parent-death delivery (see copy_process). */
    uint32_t pdeath_signal;
    uint32_t pdeath_parent_pid;
    uint64_t ignored_signals;
};

struct task_posix_timer;

struct task_cpu_itimer {
    uint64_t expiry_ns;
    uint64_t interval_ns;
};

struct task_credentials_state {
    struct user_namespace *user_ns; /**< Owning user namespace; NULL is the initial namespace. */
    uint32_t uid;
    uint32_t gid;
    uint32_t euid;
    uint32_t egid;
    uint32_t suid;
    uint32_t sgid;
    uint32_t fsuid;
    uint32_t fsgid;
    struct group_info *groups;
    uint64_t cap_effective;
    uint64_t cap_permitted;
    uint64_t cap_inheritable;
    uint64_t cap_bset;
    uint64_t cap_ambient;
    uint32_t securebits;
    refcount_t cred_reserved; /* Zero distinguishes the borrowed task view. */
    uint32_t role;
    uint32_t session_id;
    uint32_t umask;
    char username[RELIEFOS_AUTH_USERNAME_LEN];
    char home[RELIEFOS_AUTH_HOME_LEN];
    char cwd[RELIEFOS_FS_PATH_LEN];
    char root_dir[RELIEFOS_FS_PATH_LEN];
};

_Static_assert(offsetof(struct task_credentials_state, role) == sizeof(struct cred),
               "credentials must overlay exactly the typed identity prefix");
_Static_assert(offsetof(struct task_credentials_state, groups) == offsetof(struct cred, group_info) &&
               offsetof(struct task_credentials_state, cap_effective) == offsetof(struct cred, cap_effective) &&
               offsetof(struct task_credentials_state, cred_reserved) == offsetof(struct cred, usage),
               "native and Linux credential fields must agree");

struct task_terminal_state {
    uint32_t pty_id;
    uint32_t wait_pty_id;
    uint32_t controlling_pty_id;
};

struct task_loader_state {
    const void *image;
    size_t image_len;
    struct storage_node image_node;
    char path[RELIEFOS_FS_PATH_LEN];
    uint32_t exec_argc;
    uint32_t exec_envc;
    uint32_t exec_data_len;
    uint16_t exec_phnum;
    bool secure_exec;
    uint16_t exec_reserved;
    char **exec_argv;
    char **exec_envp;
    char *exec_data;
    struct reliefos_dynamic_launch dynamic_launch;
};

struct task_rlimit_state {
    uint32_t references;
    struct linux_rlimit64 cpu;
    struct linux_rlimit64 nofile;
    struct linux_rlimit64 as;
    struct linux_rlimit64 data;
    struct linux_rlimit64 rss;
    struct linux_rlimit64 locks;
    struct linux_rlimit64 msgqueue;
    struct linux_rlimit64 rttime;
    struct linux_rlimit64 sigpending;
    struct linux_rlimit64 stack;
    struct linux_rlimit64 nproc;
    struct linux_rlimit64 core;
    struct linux_rlimit64 memlock;
    struct linux_rlimit64 fsize;
    struct linux_rlimit64 nice;
    struct linux_rlimit64 rtprio;
    uint64_t cpu_ticks;
};

struct sysv_sem_array;
struct sysv_sem_wait_list;
struct sysv_sem_undo;
struct sysv_sem_undo_list;
struct task_sysv_sem_state {
    struct task_sysv_sem_state *previous, *next;
    struct sysv_sem_wait_list *list;
    struct sysv_sem_array *array;
    struct sysv_sem_undo *undo;
    struct task *task;
    struct linux_sembuf *ops;
    struct linux_sembuf fast_ops[64];
    uint64_t deadline;
    uint32_t count, blocking, number;
    int32_t pid, result;
    bool alter, timed, completed;
};

struct sysv_msg_queue;
struct sysv_message;
struct task_sysv_msg_state {
    struct task_sysv_msg_state *previous, *next;
    struct sysv_msg_queue *queue;
    struct sysv_message *message;
    struct task *task;
    uint64_t buffer, size;
    int64_t type;
    uint32_t flags, number;
    int32_t result;
    bool linked, completed;
};

struct task_mmsg_state {
    uint64_t vector, timeout_pointer;
    struct linux_timespec deadline, remaining;
    /* Start of the current message's scoped header/address/path operands.
     * Completed messages never replay slot0 after syscall-entry rewinds. */
    size_t lookup_cursor;
    uint32_t count, length, flags;
    bool active, receiving;
};

/* Stable operands for the pre-I/O syscall retry. Two inline slots
 * cover Linux's ordinary two-path operations; a linked extension has no fixed
 * operand cap. Entries own copied text and, for paths, mount/dentry references. */
struct task_lookup_path {
    struct vfs_path root,start;
    struct vfs_walk *walk;
    struct vfs_lookup_result result;
    /* An exec operand may own an inode read guard through a suspended walk.
     * result.path separately pins its provider until after guard retirement. */
    struct storage_inode_ref *read_inode;
    char *name;
    int32_t dirfd;
    uint32_t flags;
    bool allow_empty,real_ids,complete;
};
struct task_lookup_extra;
struct task_lookup_scope {
    struct task_lookup_path paths[2];
    struct task_lookup_extra *extra;
    struct vfs_namespace *ns; /* Owned from the first retained pathname operand. */
#ifdef CONFIG_FUSE_FS
    struct vfs_path created; /* O_CREAT committed before an asynchronous open. */
#endif
    uint64_t number,args[6];
    uint64_t ioctl_deadline_us; /* Absolute deadline of a suspended driver wait. */
    uint64_t ioctl_target_sequence;
    size_t cursor;
    bool armed;
};

/* A Linux clock deadline, independent of the scheduler's PIT tick epoch. */
struct task_futex_timeout {
    uint64_t ns;
    int32_t clock;
    bool armed;
};

struct task {
    /* Lazily allocated PID identity, retained independently by proc inodes. */
    struct pid *identity_token;
    /* Owned UTS scope, retained across exec and until task retirement. */
    struct uts_namespace *uts_ns;
    /* Owned network scope, retained independently by each created socket. */
    struct net_namespace *net_ns;
    /* Owned IPC scope until namespace replacement or resource release. */
    struct ipc_namespace *ipc_ns;
    struct cgroup_namespace *cgroup_ns;
    /* Active PID namespace and namespace selected for future children. */
    struct pid_namespace *pid_ns;
    struct pid_namespace *pid_ns_for_children;
    uint8_t pid_map_count;
    struct task_pid_number pid_numbers[PID_NAMESPACE_MAX_LEVEL];
    /* Owned non-root membership or zombie charge, protected by scheduler_lock. */
    struct cgroup *cgroup;
    uint64_t proc_read_chars, proc_write_chars, proc_read_calls, proc_write_calls;
    uint64_t proc_read_bytes, proc_write_bytes;
    /* Group-leader CPU time retained when retired thread slots are reused.
     * Protected by scheduler_lock; excluded from per-thread CPU clocks. */
    uint64_t retired_user_ticks, retired_system_ticks;
    struct eevdf_entity fair;
    uint32_t sched_policy;
    bool sched_reset_on_fork;
    uint64_t start_uptime_ms;
    bool no_new_privs;
    struct landlock_domain *landlock_domain; /* Owned immutable per-thread domain. */
    bool nproc_exceeded;
    /* Copied by fork/clone and retained by exec; only uname.sysname changes. */
    bool uname_linux;
    /* Process property on the thread-group leader; accessed atomically at runtime. */
    bool child_subreaper;
    /* Linux ptrace relationship and resume state, protected by the execution
     * writer and scheduler_lock where task scheduling state is changed. */
    uint32_t ptrace_tracer_pid;  /* Internal TID of the owning tracer thread. */
    uint32_t ptrace_options;
    uint32_t ptrace_event;
    uint64_t ptrace_event_message;
    uint64_t ptrace_orig_rax;
    uint64_t ptrace_debug_address[4];
    uint64_t ptrace_dr6, ptrace_dr7;
    int32_t ptrace_trap_code;
    uint32_t ptrace_vfork_done_pid;
    bool ptrace_wait_syscall_exit;
    bool ptrace_exit_notified;
    bool ptrace_exit_pending; /* Retain registers/MM until the exit event resumes. */
    bool ptrace_exit_reported;
    uint32_t ptrace_exit_signal; /* Exit status is fixed before entering the exit stop. */
    uint32_t ptrace_exec_old_tid; /* Pre-exec TID in the tracer's PID namespace. */
    bool ptrace_seized;
    bool ptrace_stopped; /* Persists after wait consumes the stop notification. */
    bool ptrace_syscall;
    bool ptrace_stop_syscall;
    bool ptrace_entry_resume;
    bool ptrace_stop_syscall_entry;
    bool ptrace_single_step;
    bool ptrace_signal_stopped;
    bool ptrace_signal_ready; /* A tracer-approved signal awaiting frame preparation. */
    struct linux_siginfo ptrace_signal_info;
    struct core_dump *core_dump;
    bool core_dumped;
#ifdef CONFIG_SECCOMP_FILTER
    struct seccomp_filter *seccomp_filter;
    uint32_t seccomp_count; /* Last published count, also visible for zombies. */
    struct task_seccomp_sigsys {
        uint64_t ip;
        int32_t nr;
        uint16_t data;
        bool pending;
    } seccomp_sigsys;
#endif
    struct task_rlimit_state limits;
    struct task_rlimit_state *shared_limits;
    uint32_t tgid;
    uint64_t process_pending_signals;
    uint64_t *shared_process_pending;
    struct kernel_sigqueue signal_queue, process_signal_queue;
    struct kernel_sigqueue *shared_process_signal_queue;
    uint64_t alarm_deadline;
    uint64_t alarm_interval_ns;
    uint64_t alarm_last_expiry;
    struct task_cpu_itimer cpu_itimers[2]; /* ITIMER_VIRTUAL and ITIMER_PROF of the group leader. */
    struct task_address_space_state *shared_mm;
    /* CLONE_VFORK links: the child points at its waiting parent and the
     * parent points at the child whose exec/exit releases it.  Both fields
     * are zero for ordinary processes and are maintained under
     * scheduler_lock. */
    struct task *vfork_parent;
    struct task *vfork_child;
    struct task_fd_table_state *shared_files;
    struct task_fs_state *shared_fs;
    struct task_lookup_scope lookup_scope;
    struct task_transfer_state *transfer_io;
    struct task_sighand_state *shared_sighand;
    uint64_t robust_list;
    uint64_t rseq_area;
    uint32_t rseq_len;
    uint32_t rseq_sig;
    uint64_t signal_stack_base;
    uint64_t signal_stack_size;
    uint32_t signal_stack_flags;
    /* Number plus one while the kernel owns a suspended invocation. */
    uint64_t restart_syscall;
    uint64_t nanosleep_deadline_ns;
    uint64_t nanosleep_remaining;
    int32_t nanosleep_clock;
    uint64_t sigwait_deadline;
    uint64_t sigwait_mask;
    uint64_t signalfd_wait_mask;
    bool signalfd_waiting;
    void *signalfd_vectors;
    struct iovec signalfd_fast_vectors[8];
    uint64_t signalfd_vector_bytes;
    uint32_t signalfd_vector_count, signalfd_read_flags;
    uint32_t sigwait_active;
    struct task_posix_timer *timers; /* Owned by the thread-group leader. */
    uint32_t next_posix_timer_id;
    bool child_waiting; /* Armed under scheduler_lock only for child-event sleep. */
    struct kernel_wait_queue *waiting_queue; /* Owns the links below while linked. */
    struct task *wait_next; /* Intrusive queue successor; protected by queue->lock. */
    struct task *wait_prev; /* Intrusive queue predecessor; protected by queue->lock. */
    uint32_t wait_minimum; /* Minimum resource threshold for satisfied wakes. */
    uint32_t poll_source_mask; /* Protected by the global poll queue while linked. */
    struct task_file *socket_receive_file;
    uint64_t socket_receive_done;
    int32_t socket_receive_pid;
    uint32_t socket_receive_uid;
    uint32_t socket_receive_gid;
    uint64_t socket_receive_message;
    uint64_t socket_receive_control_capacity;
    uint32_t socket_receive_name_capacity;
    uint32_t socket_receive_flags, socket_receive_path_length;
    uint64_t socket_receive_name;
    unsigned char socket_receive_path[111];
    struct {
        uint64_t name_length_pointer;
        uint32_t peek_cursor, peek_offset;
        bool active, complete;
    } tcp_receive;
    struct task_file *syscall_file;
    /* A blocked file operation may need a stable snapshot across retries.
     * The OFD pins the provider until this release callback has returned. */
    void *syscall_file_state;
    void (*syscall_file_state_release)(void *state);
#ifdef CONFIG_FUSE_FS
    struct fuse_request *fuse_requests; /* Wire exchanges owned by the current invocation. */
    struct fuse_inode *fuse_writer;
    struct fuse_connection *fuse_writer_connection;
    struct task_file *fuse_closing;
    uint32_t fuse_closing_fd;
    struct fuse_connection *fuse_unmount;
    uint64_t fuse_generation;
    uint64_t fuse_fault_address, fuse_fault_ip;
    bool fuse_syscall_active, fuse_waiting, fuse_daemon_eagain, fuse_fault_active;
#endif
    /* Owned inode/read-deny lease across finit_module snapshot I/O retries. */
    struct storage_inode_ref *module_file_inode;
    struct task_file *fifo_open_file; /* Unpublished endpoint held during FIFO rendezvous. */
    uint32_t tty_old_pgrp;
    struct task_pty_fd syscall_pty;
    int32_t syscall_fd;
    uint32_t syscall_file_number;
    struct {
        uint64_t buffer, count, position, done;
        bool active, cgroup_limit_applied, syncing;
        int error_before_sync;
        uint32_t cgroup_command_bytes;
    } regular_io;
    struct task_vector_state *vector_io; /* Owned imported ordinary-file iovecs. */
    uint64_t socket_io_deadline;
    bool socket_io_timed;
    struct task_mmsg_state mmsg;
    struct task_sysv_msg_state sysv_msg;
    struct task_sysv_sem_state sysv_sem;
    struct sysv_sem_undo_list *sysv_undo;
    struct task *futex_next;
    uint64_t futex_key;
    uint64_t futex_domain;
    uint64_t futex_address;
    struct task_futex_timeout futex_timeout;
    uint32_t futex_bitset;
    int32_t futex_state;
    bool futex_pi;
    struct task *futex_pi_owner;
    int32_t futex_pi_result;
    uint64_t futex_pi_page;
#define SCHED_FUTEX_WAITV_MAX 128
    uint32_t futex_waitv_count;
    uint32_t futex_waitv_index;
    uint64_t futex_waitv_domain[SCHED_FUTEX_WAITV_MAX];
    uint64_t futex_waitv_key[SCHED_FUTEX_WAITV_MAX];
    union {
        struct task_process_state process;
        struct {
            uint32_t pid;
            uint32_t parent_pid;
            uint32_t process_group;
            uint32_t process_session;
            char name_storage[SCHED_TASK_NAME_LEN];
            const char *name;
            uint64_t entry;
            uint64_t stack_top;
            uint64_t stack_low;
            uint64_t fs_base;
            uint64_t gs_base;
            uint64_t clear_child_tid;
            uint64_t wake_tick;
            uint64_t poll_deadline_ticks;
            uint64_t exit_code;
            enum task_state state;
            enum task_kind kind;
            uint32_t flags;
            uint64_t cpu_ticks;
            uint64_t cpu_user_ticks, cpu_system_ticks;
            int32_t priority;
            uint64_t affinity_mask;
            uint32_t mlockall_flags;
            uint16_t gs_selector;
            bool gs_restore_pending;
        };
    };
    union {
        struct task_address_space_state address_space;
        struct {
            struct address_space as;
            struct task_vma vmas[SCHED_TASK_VMA_MAX];
            struct task_vma *vma_extra;
            uint32_t vma_extra_count;
            uint32_t vma_extra_capacity;
            uint64_t program_break_base;
            uint64_t program_break;
            uint64_t program_data_size;
        };
    };
    union {
        struct task_fd_table_state fd_table;
        struct {
            struct task_file files[SCHED_TASK_FILE_MAX];
            struct task_file stdio_files[SCHED_TASK_STDIO_MAX];
            uint32_t closed_stdio_mask;
            struct task_file *file_extra;
            uint32_t file_extra_count;
            uint32_t file_extra_capacity;
            struct task_pty_fd *pty_fds;
            uint32_t pty_fd_count;
            uint32_t pty_fd_capacity;
            uint32_t file_references;
            uint64_t lock_owner;
        };
    };
    union {
        struct task_signal_state signal_state;
        struct {
            uint64_t pending_signals;
            uint64_t blocked_signals;
            uint64_t sigsuspend_saved_mask;
            uint32_t sigsuspend_active;
            uint32_t child_event;
            uint32_t stop_signal;
            uint32_t exit_signal;
            uint32_t parent_exit_signal;
            uint32_t parent_exit_notified;
            /* Linux task_struct::pdeath_signal, plus the creating-thread link that
             * matches real_parent for parent-death delivery (see copy_process). */
            uint32_t pdeath_signal;
            uint32_t pdeath_parent_pid;
            uint64_t ignored_signals;
        };
    };
    union {
        struct task_credentials_state credentials;
        struct cred cred_view;
        struct {
            struct user_namespace *user_ns;
            uint32_t uid;
            uint32_t gid;
            uint32_t euid;
            uint32_t egid;
            uint32_t suid;
            uint32_t sgid;
            uint32_t fsuid;
            uint32_t fsgid;
            struct group_info *groups;
            uint64_t cap_effective;
            uint64_t cap_permitted;
            uint64_t cap_inheritable;
            uint64_t cap_bset;
            uint64_t cap_ambient;
            uint32_t securebits;
            refcount_t cred_reserved; /* Zero distinguishes the borrowed task view. */
            uint32_t role;
            uint32_t session_id;
            uint32_t umask;
            char username[RELIEFOS_AUTH_USERNAME_LEN];
            char home[RELIEFOS_AUTH_HOME_LEN];
            char cwd[RELIEFOS_FS_PATH_LEN];
            char root_dir[RELIEFOS_FS_PATH_LEN];
        };
    };
    /* Root/cwd are independently owned FS objects. Scalar credential copies
     * during staged exec must neither copy nor replace their references. */
    struct task_fs_paths fs_paths;
    union {
        struct task_terminal_state terminal_state;
        struct {
            uint32_t pty_id;
            uint32_t wait_pty_id;
            uint32_t controlling_pty_id;
        };
    };
    union {
        struct task_loader_state loader_state;
        struct {
            const void *image;
            size_t image_len;
            struct storage_node image_node;
            char path[RELIEFOS_FS_PATH_LEN];
            uint32_t exec_argc;
            uint32_t exec_envc;
            uint32_t exec_data_len;
            uint16_t exec_phnum;
            bool secure_exec;
            uint16_t exec_reserved;
            char **exec_argv;
            char **exec_envp;
            char *exec_data;
            struct reliefos_dynamic_launch dynamic_launch;
        };
    };
    struct trap_frame frame;
    uint64_t signal_fault_address;
    uint32_t page_fault_signal;
    /* Heap objects have 16-byte alignment. Reserve padding so the actual
     * XSAVE image remains aligned independently of the task allocation. */
    uint8_t fpu_storage[RELIEFNT_FPU_STATE_MAX_SIZE + 63u];
    struct kernel_signal_action signal_actions[KERNEL_SIGNAL_ACTION_MAX];
    uint32_t running_cpu;
    uint32_t last_cpu;
};

/**
 * @brief Locate a task's 64-byte aligned architectural floating-point image.
 * @param task Task owning the overallocated state storage.
 * @return Aligned image with RELIEFNT_FPU_STATE_MAX_SIZE usable bytes.
 */
static inline uint8_t *sched_task_fpu_state(struct task *task)
{
    return (uint8_t *)(((uintptr_t)task->fpu_storage + 63u) & ~(uintptr_t)63u);
}

#endif

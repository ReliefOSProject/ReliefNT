/* Internal syscall helpers shared by the syscall category translation units. */
#ifndef RELIEFNT_SYSCALL_INTERNAL_H
#define RELIEFNT_SYSCALL_INTERNAL_H
#include <stdint.h>
struct vfs_namespace;
struct vfs_lookup_result;
#include <stdbool.h>

struct task;
struct task_file;
struct vfs_path;
struct trap_frame;
struct task_lookup_path;
struct storage_inode_ref;

/* Linux MAX_RW_COUNT: a signed-int byte count rounded down to a page. */
#define LINUX_MAX_RW_COUNT 0x7ffff000u

/** @brief Unshare filesystem state through either Linux syscall dispatcher.
 * @param task Current execution-owned task, required.
 * @param flags Full native unsigned long flag word, without truncation.
 * @return Zero, EINVAL for unsupported flags, EPERM without effective
 * CAP_SYS_ADMIN for CLONE_NEWNS, or the original snapshot error.
 * Mount graph creation requires authority in the initial user namespace.
 */
int64_t syscall_unshare(struct task *task, uint64_t flags);

/** @brief Join the mount namespace pinned by a normal nsfs descriptor.
 * @param task Live caller under exclusive kernel execution ownership.
 * @param fd Native descriptor number, already reduced to 32 bits.
 * @param type Zero or CLONE_NEWNS, already reduced to 32 bits.
 * @return Zero, EBADF for an invalid/O_PATH FD, EINVAL for an unsupported
 * type, FD or shared filesystem state, or EPERM for missing capabilities.
 * Mount graph entry checks capabilities in the initial user namespace.
 */
int64_t syscall_setns(struct task *task, int32_t fd, uint32_t type);

/* Entry-private marker for a retryable mmap file-metadata operation. */
#define KERNEL_MMAP_FILE_IO_RETRY (-4098LL)
/* A competing task owns storage; no swap I/O was queued or accepted. */
#define KERNEL_SYSCALL_SWAP_CONTENDED (-4099LL)
/* A loaded exec passed its irreversible cleanup boundary and must resume. */
#define KERNEL_SYSCALL_EXEC_COMMIT_WAIT (-4101LL)
#define KERNEL_SYSCALL_EXEC_FATAL (-4102LL)
/* A scoped mincore output page needs an outer-writer reclaim attempt. */
#define KERNEL_SYSCALL_MINCORE_RECLAIM (-4104LL)
/* An unsubmitted scalar regular read needs an outer-writer reclaim attempt. */
#define KERNEL_SYSCALL_REGULAR_READ_RECLAIM (-4105LL)
/* Open path setup, or one unsubmitted native lookup, needs bounded reclaim. */
#define KERNEL_SYSCALL_OPEN_PATH_RECLAIM (-4106LL)
/* Private VFS signal: a native lookup's workspace failed before its I/O. */
#define VFS_NATIVE_LOOKUP_RECLAIM (-4107)
/* AF_UNIX connect is waiting for pathname I/O before checking the listener. */
#define KERNEL_SYSCALL_UNIX_CONNECT_IO_WAIT (-4108LL)
/* The caller must retry a cache-only or concurrently displaced scoped walk. */
#define KERNEL_SYSCALL_PATH_RETRY (-4109LL)
#ifdef CONFIG_SECCOMP_FILTER
/** @brief Complete or repark an already admitted syscall inside the scheduler.
 * @param task Current CPU's selected task with a kernel rewind marker, active
 * CR3 and restored FPU. Requires the outer execution writer, no other locks.
 * @return True when the saved frame is ready, false for a new wait or exit.
 */
bool syscall_resume_parked(struct task *task);
#endif
#ifdef CONFIG_SWAP
/** @brief Reclaim before an open's import, walk or unsubmitted native lookup.
 * @param task Current task under sole outer execution ownership.
 * @param frame Original syscall registers, borrowed only for this call.
 * @return Zero to retry, a blocked marker, or terminal ENOMEM. The scoped
 * graph and root/cwd references remain owned through waits and cancellation.
 */
int64_t syscall_open_path_reclaim(struct task *task, const struct trap_frame *frame);
/** @brief Reclaim before a scalar regular read's unsubmitted output slice.
 * @param task Current task under sole outer execution ownership.
 * @param frame Live syscall registers, borrowed only for this transaction.
 * @return Completed read result, private retry marker, or terminal errno.
 * The pinned OFD and scalar progress survive waits; user pages are revalidated.
 */
int64_t syscall_regular_read_reclaim(struct task *task, const struct trap_frame *frame);
/** @brief Advance one bounded reclaim step for a scoped mincore output page.
 * @param task Current task under sole outer execution ownership.
 * @param frame Live syscall registers, borrowed only for this transaction.
 * @return Completed mincore result, a private retry marker, or terminal error.
 * No pointer or lock survives a wait; each retry revalidates the remaining MM.
 */
int64_t syscall_mm_mincore_reclaim(struct task *task, const struct trap_frame *frame);
#endif
/** @brief Map for the syscall entry, preserving file I/O versus final errors.
 * @param addr Address hint. @param len Bytes. @param prot Protection bits.
 * @param flags Mapping flags. @param fd File descriptor. @param offset File offset.
 * @return Mapped address, negative errno, or KERNEL_MMAP_FILE_IO_RETRY for
 * a retryable file-metadata operation. No userspace ABI or task layout changes.
 */
int64_t syscall_mm_mmap_dispatch(uint64_t addr, uint64_t len, uint64_t prot,
                                 uint64_t flags, uint64_t fd, uint64_t offset);
/** @brief Cancel a suspended two-descriptor copy before retiring its OFDs.
 * @param task Owner under execution ownership, nullable.
 * Detaches state and unlinks its wait record first, then drains any provider
 * wait before freeing staging bytes,
 * releases its offset reservations and both canonical OFDs. Final puts may
 * perform I/O; no scheduler/graph/module spinlock may span this operation.
 */
void task_transfer_cancel(struct task *task);
/** @brief Retire a suspended transfer when a different invocation replaces it.
 * @param task Calling task under execution ownership, nullable.
 * @param frame Current syscall registers, required with task.
 * Matching meaningful arguments keep original descriptors/offset snapshots;
 * RT_SIGRETURN follows the common suspended-call policy. No allocation or new
 * I/O; cancellation may drain old I/O before primary descriptor admission.
 */
void task_transfer_enter(struct task *task,const struct trap_frame *frame);
/** @brief Preserve accepted copy progress before signal cancellation.
 * @param task Current execution-owned task, nullable.
 * @return Accepted bytes, zero before any output, or EFAULT publishing changed
 * user offset mappings. Drains an outstanding provider wait before publishing
 * offsets; never rereads their input values. Retains the state/OFDs for common
 * cancellation. No scheduler/graph/module spinlock may span this operation.
 */
int64_t task_transfer_interrupt(struct task *task);
#ifdef CONFIG_SWAP
/** @brief Prepare completed transfer offsets before a caught signal is dequeued.
 * @param task Current execution-owned transfer owner, nullable.
 * @return Zero, prerequisite swap contention, or terminal page error. Any
 * pending request belonging to this transfer is drained before page-in.
 */
int task_transfer_prepare_interrupt(struct task *task);
#endif
/** @brief Prepare stable lookup operands for a path syscall or its I/O retry.
 * @param task Current task under execution ownership, nullable.
 * @param frame Borrowed current syscall registers, required with a task.
 * Matching number/arguments reset the operand cursor while retaining copied
 * names, the graph and exact root/dirfd objects. A different call retires them.
 * Non-path calls allocate/pin nothing. No scheduler/module lock may span final
 * retirement callbacks; this function performs no new filesystem I/O.
 */
void task_lookup_scope_begin(struct task *task,const struct trap_frame *frame);
/** @brief Obtain this lookup's retry slot, with no fixed operand count limit.
 * @param task Borrowed task under execution ownership, nullable.
 * @param out Receives a borrowed empty/saved operand, or NULL for unscoped use.
 * @return Zero or negative errno. Extra slots may allocate; saved names/paths
 * remain owned by the task until task_lookup_scope_cancel. The caller populates
 * an empty slot only after validation and before entering retryable VFS I/O.
 */
int task_lookup_scope_next(struct task *task,struct task_lookup_path **out);
/** @brief Borrow an existing scoped operand without allocating or advancing. */
struct task_lookup_path *task_lookup_scope_at(struct task *task,uint64_t index);
/* Private lookup-slot discriminators. Keep each group contiguous so additions
 * cannot collide silently with a different slot's cleanup ownership. */
enum task_lookup_private_kind {
    METADATA_RESULT_READLINK = 0x10000001u,
    METADATA_RESULT_STAT,
    METADATA_RESULT_STATFS,
    SOCKET_BATCH_META_KIND = 0x10000010u,
    SOCKET_BATCH_RECEIPT_KIND,
    MINCORE_PROGRESS_KIND = 0x10000020u,
    TASK_LOOKUP_PROCESS_VM_KIND,
    /* A prlimit retry retains this PID identity, not a task/MM pointer. */
    TASK_LOOKUP_PRLIMIT_IDENTITY_KIND,
    TASK_LOOKUP_PATH_IMPORT_KIND,
    TASK_LOOKUP_TEXT_IMPORT_KIND,
    TASK_LOOKUP_EXEC_IMPORT_KIND,
    TASK_LOOKUP_DIRENT_KIND,
    TASK_LOOKUP_POLL_KIND,
    TASK_LOOKUP_BLOCK_SIZE_KIND,
    TASK_LOOKUP_SELECT_KIND,
    TASK_LOOKUP_FB_CMAP_KIND,
    TASK_LOOKUP_EXEC_GUARD_KIND = 0x20000000u,
    TASK_LOOKUP_BINARY_IMPORT_KIND = 0x40000000u,
    TASK_LOOKUP_MODULE_IMAGE_KIND = 0x40000031u,
    TASK_LOOKUP_MODULE_NAME_KIND,
    TASK_LOOKUP_MODULE_PARAMETERS_KIND,
};
/* Scoped open retains its text/paths and optionally its walker while an
 * initial walk or unsubmitted native workspace is reclaimed. Low bits remain
 * VFS flags. */
#define TASK_LOOKUP_OPEN_WALK_RECLAIM_FLAG 0x80000000u
_Static_assert(METADATA_RESULT_STATFS < SOCKET_BATCH_META_KIND &&
               SOCKET_BATCH_RECEIPT_KIND < MINCORE_PROGRESS_KIND &&
               TASK_LOOKUP_FB_CMAP_KIND < TASK_LOOKUP_EXEC_GUARD_KIND &&
               TASK_LOOKUP_EXEC_GUARD_KIND < TASK_LOOKUP_BINARY_IMPORT_KIND &&
               TASK_LOOKUP_BINARY_IMPORT_KIND < TASK_LOOKUP_MODULE_IMAGE_KIND &&
               TASK_LOOKUP_MODULE_PARAMETERS_KIND < TASK_LOOKUP_OPEN_WALK_RECLAIM_FLAG,
               "lookup slot kind groups overlap");
/* Private scope destructor for process_vm retry ownership. */
/** @brief Release a detached process_vm retry snapshot and identity once.
 * @param state Owned private scope, nullable; no stale MM pointer is followed.
 */
void task_process_vm_scope_release(void *state);
/** @brief Retire copied lookup inputs, held paths and the graph once.
 * @param task Owner under execution ownership, nullable; empty scopes are cheap.
 * Detaches state before releasing references, so signals, changed calls, exit
 * and final syscall return share one cleanup. Final backend puts may perform
 * I/O; caller holds no scheduler, module-table or graph spinlock.
 */
void task_lookup_scope_cancel(struct task *task);
/** @brief Resolve a kernel-owned at-path using actual task root/cwd/OFD objects.
 * @param ns Initial live namespace under execution ownership; retained by a scope.
 * @param task Borrowed current task with initialized root/cwd references.
 * @param dirfd Linux descriptor or AT_FDCWD, ignored for absolute input.
 * @param raw Borrowed NUL-terminated kernel input, bounded by VFS_PATH_MAX.
 * @param allow_empty Permit an empty input to reference cwd or the exact OFD.
 * Anonymous non-path descriptors require the calling syscall's separate OFD
 * operation; this path-only interface never invents names for them.
 * @param real_ids Select real credentials for access(2) directory search.
 * @param lookup_flags VFS_LOOKUP_FOLLOW/PARENT/MISSING policy.
 * @param out Empty result owning one path on success; parent mode also returns
 * the unresolved component and trailing-slash state.
 * @return Zero or negative errno with no references transferred on error.
 * Directory search checks run before consuming components, including dot-dot.
 * An active syscall scope owns the graph and a snapshot of the input, root and
 * starting path across EAGAIN; final return or cancellation releases them.
 * No pathname display cache or global text-prefix routing participates.
 */
int resolve_kernel_object_at_flags(struct vfs_namespace *ns,struct task *task,int32_t dirfd,
                                     const char *raw,bool allow_empty,bool real_ids,
                                     uint32_t lookup_flags,struct vfs_lookup_result *out);

struct reliefos_permissions;

/** @brief Derive authorized creation metadata from a retained parent directory.
 * @param task Caller with stable filesystem credentials. @param parent Containing directory.
 * @param type Native inode type. @param mode Requested permissions.
 * @param out Output mode and owner before applying the creation umask or ACL.
 * @return Zero or negative Linux errno.
 */
int syscall_creation_mode(struct task *task, const struct vfs_path *parent,
                          uint32_t type, uint32_t mode, struct reliefos_permissions *out);
/** @brief Check directory write/search and sticky-directory removal permission.
 * @param task Caller with stable credentials. @param parent Containing directory.
 * @param member Optional removal target. @return Zero or negative Linux errno.
 */
int syscall_mutation_parent(struct task *task, const struct vfs_path *parent,
                            const struct vfs_path *member);

struct task_user_text {const char *text;char *allocation;};
/** @brief Resume a scoped pathname/text import from its accepted byte prefix.
 * @param task Current execution-owned task. @param slot Optional owned slot.
 * @param user_ptr Original user string. @param maximum Capacity including NUL.
 * @param allow_null Accept NULL as an empty string. @param kind Private slot tag.
 * @param out Borrowed scoped text or owned unscoped allocation on success.
 * @return Zero, errno, or private contention. Scoped storage is retired by
 * common cancellation; no user pointer or VMA is retained across the wait.
 */
int task_lookup_text_resume(struct task *task,struct task_lookup_path *slot,
                            uint64_t user_ptr,uint32_t maximum,bool allow_null,
                            uint32_t kind,struct task_user_text *out);
/** @brief Copy a counted binary user operand once across matching retries.
 * @param task Borrowed caller with optional active lookup scope.
 * @param user_ptr Readable user bytes, checked for the entire counted range.
 * @param length Byte count from one through INT32_MAX; each caller validates its own ABI limit.
 * @param out Empty output borrowing scoped bytes or owning allocation when
 * unscoped; caller always kernel_free(out->allocation). No NUL is required.
 * @return Zero or negative errno. Embedded NUL bytes survive unchanged;
 * scoped storage belongs to common cancellation. No inode I/O or locks occur.
 */
int task_lookup_user_bytes(struct task *task,uint64_t user_ptr,uint32_t length,struct task_user_text *out);
/** @brief Copy a bounded non-path string once across syscall I/O retries.
 * @param task Borrowed caller with optional active lookup scope.
 * @param user_ptr User string address; checked through its terminating NUL.
 * @param maximum Capacity including NUL, from one through VFS_PATH_MAX.
 * @param allow_null Treat a NULL address as an empty string when true.
 * @param out Empty output borrowing text from the active scope, or owning
 * allocation when unscoped; caller always kernel_free(out->allocation).
 * @return Zero or negative errno. The task owns an active scope's copy until
 * common cancellation. Matching retries never reread changed/unmapped user
 * text. No namespace lookup, inode reference or lock is acquired here.
 */
int task_lookup_user_text(struct task *task,uint64_t user_ptr,uint32_t maximum,
                            bool allow_null,struct task_user_text *out);
/** @brief Exclude writers from an actual executable operand through retries.
 * @param task Borrowed caller with an optional active lookup scope.
 * @param path Borrowed actual regular inode; caller authorizes execution.
 * @param temporary Required output, NULL for scope-owned guards. Unscoped
 * callers receive one inode/deny reference and must allow_write then put it
 * before releasing their own path/provider pin.
 * @return Zero or negative type/allocation/ETXTBSY/overflow errno. Scoped
 * guards retain the path and survive matching retries without double-denial;
 * common cancellation allows writes before dropping inode/provider pins.
 * Execution ownership required; no graph/module lock spans backing callbacks.
 */
int task_lookup_exec_guard(struct task *task,const struct vfs_path *path,
                             struct storage_inode_ref **temporary);

/** @brief Borrow a live numeric descriptor slot without promoting its OFD.
 * @param task Execution-owned task/fd table, nullable. @param fd Linux descriptor number.
 * @return Borrowed live slot or NULL, including stdio/grown tables. No reference
 * is acquired, no allocation/lock/wait occurs; retain the canonical description
 * before any operation that can suspend ownership or permit fd-table reuse.
 */
struct task_file *task_descriptor_for_fd(struct task *task, int fd);
/**
 * @brief Reserve the lowest available descriptor and initialize its table-owned slot.
 * @param task Required live table owner under the execution transaction.
 * @param minimum Inclusive descriptor lower bound.
 * @param slot Required writable borrowed-slot output, assigned only on success.
 * @return Descriptor number or negative validation/resource errno without consuming a slot on failure.
 * Task context, serialized against table mutation; storage may grow. Caller constructs the OFD before publication or rolls back with task_discard_file_fd.
 */
int task_allocate_fd(struct task *task, int minimum, struct task_file **slot);
/**
 * @brief Roll back a reserved descriptor and its partially constructed resources.
 * @param task Required table owner under execution ownership.
 * @param fd Reserved descriptor to consume; stdio closure masks are updated.
 * Task context, serialized against close/dup. Releases record locks and file resources; final callbacks may run, so no table/provider spinlock may span this call.
 */
void task_discard_file_fd(struct task *task, int fd);
/**
 * @brief Install a descriptor alias retaining the original canonical OFD.
 * @param destination Required unused writable table slot, distinct from source.
 * @param source Borrowed live descriptor or canonical OFD stable against close.
 * @return Zero, EBADF for invalid input, or ENOMEM if canonical promotion fails.
 * Execution-owned task context; promotion may allocate. Success transfers a table-owned reference into destination, later consumed by normal close.
 */
int task_file_reference(struct task_file *destination, struct task_file *source);
/** @brief Retain an existing OFD in the lowest free descriptor at or above minimum.
 * @return New fd or negative errno. Execution-owned, no new opener credentials.
 */
int task_install_fd_reference(struct task *task, int minimum, struct task_file *source,
                              uint32_t fd_flags);
/**
 * @brief Acquire a transient canonical OFD reference, promoting inline state if needed.
 * @param source Borrowed live descriptor/OFD, stable against concurrent close.
 * @return Owned canonical OFD reference or NULL for invalid input or promotion OOM.
 * Execution-owned task context; promotion may allocate. Release exactly once with task_file_put; the reference preserves the original provider and backing.
 */
struct task_file *task_file_get(struct task_file *source);

/** @brief Bind an authorized held path to the canonical open-file description.
 * @param file Live descriptor or canonical OFD under execution ownership,
 * without an active attachment writer charge.
 * @param path Borrowed path; NULL clears the previous binding.
 * Ignores descriptions with an active writer charge. Otherwise takes the
 * new reference before dropping the old one, without allocation.
 * Dup/fork/in-flight/VMA references share this one OFD-owned mount lifetime;
 * final close releases it after file/device callbacks. No graph lock is held.
 */
void task_file_bind_path(struct task_file *file,const struct vfs_path *path);
/**
 * @brief Consume one transient OFD reference and perform final resource cleanup.
 * @param description Owned canonical reference from task_file_get, or NULL.
 * Execution-owned task context, serialized with descriptor mutations. Final put detaches epoll watchers and runs original file/provider cleanup before heap release; no registry spinlock spans those callbacks.
 */
void task_file_put(struct task_file *description);
/**
 * @brief Resolve the stable OFD bound to the current syscall or descriptor.
 * @param task Current task; NULL returns NULL.
 * @param fd Linux descriptor number whose in-flight syscall pin may override lookup.
 * @return Borrowed stable file description, or NULL when the descriptor is not a file.
 * @note Caller serializes with descriptor mutation; the returned pointer is not retained.
 */
struct task_file *task_file_for_io(struct task *task, int fd);

#include <reliefnt/sched.h>

/** @brief Borrow the graph for current or resumed syscall pathname operations.
 * @param task Execution-owned caller, or NULL.
 * @return The retained scope graph, or the caller's filesystem graph before
 * its first captured operand. A caller that cancels the scope must first pin
 * the graph if it still needs it. No I/O or reference transfer occurs here.
 */
static inline struct vfs_namespace *task_lookup_namespace(const struct task *task)
{
    if(task && task->lookup_scope.ns)return task->lookup_scope.ns;
    return sched_task_namespace(task);
}

/**
 * @brief Transfer regular-file or genuine block-node data, retaining progress across retries.
 * @param task Current task, with dispatcher-owned retry state.
 * @param file Authorized canonical OFD retaining its actual provider path.
 * @param buffer User buffer already validated by the dispatcher for count bytes.
 * @param count Requested byte count; capped at Linux MAX_RW_COUNT.
 * @param position Byte offset for positional I/O; otherwise use the shared file offset.
 * @param writing Whether to write rather than read.
 * @param positional Whether to preserve the shared file offset.
 * @return Bytes transferred, negative errno, or -EAGAIN with saved retry progress.
 * Execution-owned; no graph/module lock spans I/O. Regular reads/writes,
 * append metadata and sync use the same retained provider, preserving the
 * OFD cursor and actual inode after diagnostic names change. Genuine block
 * nodes retain their validated block-service path.
 */
int64_t syscall_regular_io(struct task *task, struct task_file *file,
                           uint64_t buffer, uint64_t count, uint64_t position,
                           bool writing, bool positional);
void task_regular_file_init(struct task_file *file);

/** @brief Release a regular-I/O stage after its provider request is drained.
 * @param task Execution-owned owner, nullable. A pending provider must first be
 * canceled with storage_drain_task_io; no raw user VA is dereferenced here.
 */
void task_regular_io_stage_cancel(struct task *task);
/** @brief Cancel a task's private socket-send stage before dropping its OFD. */
void task_socket_stage_cancel(struct task *task);
/** @brief Retire a socket-send stage when new syscall registers do not match. */
void task_socket_stage_enter(struct task *task,const struct trap_frame *frame);
/** @brief True while a received packet is owned pending bounded output. */
bool task_socket_stage_receive_accepted(const struct task *task);
/** @brief True for an accepted batch message or terminal batch result awaiting output. */
bool task_socket_batch_accepted(struct task *task);
/** @brief Prepare bounded interrupted-receive metadata before signal dequeue. */
int task_socket_signal_prepare(struct task *task);
/** @brief Publish interrupted non-batch receive metadata once. */
int task_socket_signal_finish(struct task *task);
/** @brief Prepare bounded interrupted batch length/timeout output. */
int task_socket_batch_signal_prepare(struct task *task);

/** @brief Execute native SysV semaphore calls under the kernel execution lock. */
int64_t syscall_sysv_sem(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);
/** @brief Cancel an in-flight semaphore operation without applying persistent undo records. */
void task_sysv_sem_cancel(struct task *task);
/** @brief Check whether completion or timeout precedes signal delivery. */
bool task_sysv_sem_ready(const struct task *task);

/** @brief Execute native SysV message queue operations under the execution lock. */
int64_t syscall_sysv_msg(uint64_t number, uint64_t a0, uint64_t a1,
                         uint64_t a2, uint64_t a3, uint64_t a4);
/** @brief Release a task's pending SysV operation on completion, signal, exec or exit. */
void task_sysv_msg_cancel(struct task *task);

/** @brief Execute process_vm_readv/writev against a task pinned by the execution lock. */
int64_t syscall_process_vm(int32_t pid, uint64_t local, uint64_t local_count,
                           uint64_t remote, uint64_t remote_count, uint64_t flags, bool write);

int64_t syscall_signalfd(int32_t fd, uint64_t mask, uint64_t size, uint32_t flags);
short task_signalfd_poll(struct task *task, const struct task_file *file);
int64_t task_signalfd_read(struct task *task, struct task_file *file, uint64_t buffer, uint64_t count);
int64_t task_signalfd_readv(struct task *task, struct task_file *file, uint64_t vectors,
                           uint64_t count, uint32_t flags);

/** @brief Create an inotify OFD with Linux init1 flags. */
int64_t syscall_inotify_init(uint32_t flags);
/** @brief Add/replace an inode watch using a checked user pathname. */
int64_t syscall_inotify_add_watch(int fd, uint64_t pathname, uint32_t mask);
/** @brief Remove a watch and enqueue its IN_IGNORED event. */
int64_t syscall_inotify_rm_watch(int fd, int wd);
/** @brief Snapshot readable poll bits on the pinned inotify OFD. */
short task_inotify_poll(const struct task_file *file);
/** @brief Copy FIONREAD's queued byte count to checked user memory. */
int64_t task_inotify_fionread(struct task *task, const struct task_file *file, uint64_t output);
/** @brief Read complete inotify records with Linux copy-fault semantics. */
int64_t task_inotify_read(struct task *task, struct task_file *file,
                          uint64_t buffer, uint64_t count);

struct socket_message_result {
    uint64_t requested;
    uint32_t flags;
};
/** @brief Transfer one message through an admitted socket description.
 * @param task Borrowed caller under execution ownership.
 * @param file Original retained socket OFD across blocking retries.
 * @param message User native msghdr input/output address.
 * @param flags Native MSG flags.
 * @param receiving Select recvmsg instead of snapshotting outgoing metadata.
 * @param batch Whether a message batch owns progress and partial completion.
 * @param result Required requested-byte and result-flag output.
 * @return Bytes, negative errno or internal blocking sentinel. Outgoing
 * header/iovecs/address/path remain scope-owned until common cancellation;
 * no graph/module spinlock spans callbacks. Provider paths stay pinned.
 */
int64_t task_socket_message(struct task *task, struct task_file *file, uint64_t message,
                            uint32_t flags, bool receiving, bool batch,
                            struct socket_message_result *result);
/** @brief Transfer one INET datagram from a retry-stable native iovec array.
 * @param task Current task. @param file Admitted socket OFD. @param address User vectors.
 * @param count Vector count. @param writing Select writev. @return Bytes, errno or retry marker. */
int64_t task_inet_vector_user(struct task *task,struct task_file *file,uint64_t address,
                              uint32_t count,bool writing);
/** @brief Read and clear, or set, a socket's deferred receive error. */
int task_socket_message_error(struct task_file *file, int error, bool setting);
/** @brief Iterate a message batch while retaining its current operand cursor.
 * @param receiving Select recvmmsg rather than sendmmsg.
 * @param fd Signed user descriptor, admitted by the common dispatcher.
 * @param vector User native mmsghdr array.
 * @param length Message count, capped to UIO_MAXIOV for sending only.
 * @param flags Native MSG flags, validated by the socket implementation.
 * @param timeout User recvmmsg timespec address, or zero.
 * @return Completed message count, negative errno or internal blocking
 * sentinel. Execution ownership required; current-message operands survive
 * retries without repeating completed messages. No lock spans socket I/O.
 */
int64_t syscall_socket_mmsg(bool receiving, int fd, uint64_t vector,
                            uint32_t length, uint32_t flags, uint64_t timeout);
/** @brief Complete an interrupted message batch using the target task's address space. */
int64_t task_socket_mmsg_interrupt(struct task *task, uint64_t received);

int64_t syscall_nanosleep(int32_t clock, uint32_t flags, uint64_t request, uint64_t remaining);
int64_t syscall_itimer(bool setting, int32_t which, uint64_t value, uint64_t old_value);
int64_t syscall_timer_create(uint64_t clockid, uint64_t sevp, uint64_t timerid);
int64_t syscall_timer_delete(uint64_t timerid);
int64_t syscall_timer_settime(uint64_t timerid, uint64_t flags, uint64_t value, uint64_t old_value);
int64_t syscall_timer_gettime(uint64_t timerid, uint64_t value);
int64_t syscall_timer_getoverrun(uint64_t timerid);
int64_t syscall_rt_sigtimedwait(uint64_t mask, uint64_t info, uint64_t timeout, uint64_t sigset_size);

#define TASK_PIPE_CAP 65536u

/**
 * @brief Resolve a table descriptor to its canonical open-file description.
 * @param task Borrowed table owner.
 * @param fd Descriptor number to resolve.
 * @return Borrowed canonical OFD or NULL; no reference is acquired.
 * Execution-owned task context. Keep table ownership through use or take an independent task_file_get reference before permitting concurrent close.
 */
struct task_file *task_file_for_fd(struct task *task, int fd);
int task_fd_descriptor_flags(struct task *task, int fd);
/**
 * @brief Check the retained file access mode without acquiring a reference.
 * @param file Borrowed stable OFD; NULL preserves the legacy read-only default.
 * @return One for RDONLY/RDWR, zero otherwise.
 * Execution-owned task context; no allocation, locks, user access or ownership transfer.
 */
int file_can_read(const struct task_file *file);
/**
 * @brief Check whether the retained file access mode permits writes.
 * @param file Borrowed stable OFD, nullable.
 * @return One for WRONLY/RDWR, zero otherwise, including NULL.
 * Execution-owned task context; no allocation, locks, user access or ownership transfer.
 */
int file_can_write(const struct task_file *file);
int storage_errno(int ret);
/**
 * @brief Open a named FIFO, retaining a private endpoint across blocking retries.
 * @param task Current task under the kernel execution lock.
 * @param node Resolved FIFO inode, or NULL when resuming its open.
 * @param flags Linux open flags.
 * @param path Resolved absolute path for fd metadata.
 * @return Descriptor, negative errno, or KERNEL_SYSCALL_BLOCKED for an interruptible wait.
 */
int task_fifo_open(struct task *task, const struct storage_node *node, uint32_t flags, const char *path);
/** @brief Open an authorized anonymous pipe through its retained VFS identity.
 * @param task Current descriptor owner under execution ownership.
 * @param path Held anonymous-pipe inode, already access checked by the caller.
 * @param flags Linux open flags, excluding O_PATH.
 * @return New descriptor or negative errno. No FIFO partner rendezvous occurs.
 * A metadata-only retained inode can start a new, empty pipe after last close.
 */
int task_pipe_open(struct task *task, const struct vfs_path *path, uint32_t flags);
/**
 * @brief Cancel an unpublished FIFO endpoint on signal, exit or failed open.
 * @param task Task whose pending FIFO open should be released; may be NULL.
 */
void task_fifo_cancel(struct task *task);
/** @brief Acquire endpoint counts for a newly owned pipe description.
 * @param file Pinned pipe description under execution ownership.
 */
void task_pipe_retain(struct task_file *file);
/** @brief Release an endpoint, wake peers and reclaim the final pipe and ring.
 * @param file Retiring owned pipe description under execution ownership.
 */
void task_pipe_release(struct task_file *file);
/** @brief Read buffered bytes, EOF or an interruptible empty-pipe retry.
 * @param file Pinned readable description under exclusive execution ownership.
 * @param buffer Validated writable destination for length bytes.
 * @param length Maximum byte count.
 * @return Byte count, zero at EOF, or negative EBADF/EAGAIN.
 */
int task_pipe_read(struct task_file *file, void *buffer, uint32_t length);
/** @brief Write pipe bytes atomically up to PIPE_BUF and signal absent readers.
 * @param file Pinned writable description under exclusive execution ownership.
 * @param buffer Validated source for length bytes.
 * @param length Requested byte count.
 * @return Bytes accepted or negative EBADF/EPIPE/EAGAIN; EPIPE also raises SIGPIPE.
 */
int task_pipe_write(struct task_file *file, const void *buffer, uint32_t length);
/** @brief Try a resident anonymous-pipe transfer using a per-pipe data lock.
 * @param file Borrowed OFD pinned by shared or exclusive execution ownership.
 * @param buffer Prepared resident bytes, writable for reads; zero length may be NULL.
 * @param length Bounded bytes to copy. @param writing True to write, false to read.
 * @param result Required output, unchanged on fallback.
 * @return True on completion; false without mutation for waits, SIGPIPE,
 * named pipes or invalid access. Gate ownership excludes close/resize/reclaim;
 * no allocator, user fault or provider callback is permitted while data is locked.
 */
bool task_pipe_try_io(struct task_file *file, void *buffer, uint32_t length,
                       bool writing, int *result);
/** @brief Query readiness and enable subsequent poll notifications for this pipe.
 * @param file Pinned description under exclusive execution ownership.
 * @param events Requested Linux poll bits.
 * @return Ready event bits or POLLNVAL for a stale/nonpipe description.
 */
short task_pipe_poll(const struct task_file *file, short events);
/** @brief Query or resize one pipe's byte capacity under execution ownership.
 * @param file Borrowed pipe description, readable or writable.
 * @param setting True for F_SETPIPE_SZ, false for F_GETPIPE_SZ.
 * @param bytes Requested unsigned Linux int capacity; ignored for queries.
 * @return Actual page-rounded capacity or negative EBADF/EINVAL/EBUSY/EPERM/ENOMEM.
 */
int64_t task_pipe_capacity(struct task_file *file, bool setting, uint32_t bytes);
/** @brief Snapshot unread bytes for FIONREAD without consuming the pipe.
 * @param file Borrowed read/write endpoint, pinned by execution ownership.
 * @return Buffered byte count or -EBADF for a stale/nonpipe endpoint. Takes
 * only the pipe data lock; no usercopy, allocation, wait or ownership change.
 */
int task_pipe_available(const struct task_file *file);
/**
 * @brief Receive through the original pinned Internet socket without changing OFD flags.
 * @param file Borrowed live socket retained by syscall admission.
 * @param buffer Writable validated length-byte destination.
 * @param length Maximum bytes, zero allowed.
 * @param flags Stream PEEK/DONTWAIT or datagram/packet receive flags.
 * @return Bytes, EOF, negative errno or the blocking sentinel. Unsupported
 * stream flags fail before consumption. Caller holds execution ownership;
 * peeking preserves the queue and per-call DONTWAIT never changes O_NONBLOCK.
 */
int task_inet_recv(struct task_file *file, void *buffer, uint32_t length, uint32_t flags);
/**
 * @brief Read available socket bytes using the shared descriptor's ordinary policy.
 * @param file Original syscall-pinned Internet socket description.
 * @param buffer Writable validated length-byte destination.
 * @param length Maximum bytes, zero allowed.
 * @return Bytes, EOF, negative errno or the blocking sentinel. Execution-owned;
 * no descriptor flags or ownership are transferred by this wrapper.
 */
int task_inet_read(struct task_file *file, void *buffer, uint32_t length);
/** @brief Query the native family of a pinned network socket.
 * @param file Borrowed socket OFD. @return Linux family or negative errno. */
int task_inet_family(const struct task_file *file);
int task_net_control(struct task_file *file, uint32_t request, uint64_t address);
/** @brief Queue Internet socket data under execution ownership.
 * @param file Retained OFD. @param buffer Readable kernel bytes. @param length Byte count.
 * @return Accepted bytes, errno or BLOCKED using the OFD nonblocking policy.
 */
int task_inet_write(struct task_file *file, const void *buffer, uint32_t length);
short task_inet_poll(const struct task_file *file, short events);
void task_inet_retain(struct task_file *file);
void task_inet_release(struct task_file *file);
void task_socket_retain(struct task_file *file);
void task_socket_collect(void);
void task_socket_release(struct task_file *file);
int task_socket_read(struct task_file *file, void *buffer, uint32_t length);
/** @brief Receive UNIX data into a stable kernel pipe page or complete packet buffer.
 * @param file Retained UNIX OFD. @param buffer Writable kernel mapping.
 * @param length Destination capacity, bounding packet truncation.
 * @param nonblocking Apply SPLICE_F_NONBLOCK to streams, as in Linux.
 * @return Bytes, EOF, errno or BLOCKED.
 * Execution-owned; preserves OFD nonblocking policy and consumes ancillary rights.
 * Positive progress returns without a user-buffer receive continuation.
 */
int task_socket_splice_read(struct task_file *file, void *buffer, uint32_t length, bool nonblocking);
int task_socket_write(struct task_file *file, const void *buffer, uint32_t length);
/** @brief Inspect a retained UNIX endpoint's stream message model.
 * @param file Retained UNIX socket OFD under execution ownership.
 * @return True for SOCK_STREAM, false for a packet endpoint or invalid handle.
 */
bool task_socket_is_stream(const struct task_file *file);
#ifdef CONFIG_SWAP
/** @brief Import and send a bounded UNIX message through the original OFD.
 * @param task Caller. @param file Pinned socket. @param address User source.
 * @param length Original byte count. @return Accepted bytes, errno or wait.
 */
int task_socket_send_user(struct task *task,struct task_file *file,uint64_t address,uint32_t length);
/** @brief Receive through the bounded UNIX staging path, including recvfrom. */
int task_socket_receive_user(struct task *task,struct task_file *file,uint64_t address,uint64_t length,
                             uint32_t flags,uint64_t name,uint64_t name_length_pointer);
/** @brief Import vector metadata once and stage one UNIX socket transfer. */
int task_socket_vector_user(struct task *task,struct task_file *file,uint64_t vectors,uint32_t count,bool writing);
#endif
struct iovec;
int task_socket_vector(struct task_file *file, const struct iovec *vectors,
                       uint32_t count, uint64_t total, bool writing);
short task_socket_poll(const struct task_file *file, short events);
/**
 * @brief Returns the receive-generation counter for a UNIX stream socket.
 * @param file Open socket file description to inspect.
 * @return Monotonic receive generation, or zero for non-UNIX sockets.
 */
uint64_t task_socket_event_generation(const struct task_file *file);
/**
 * @brief Snapshot peer send-buffer retirement or space recovery for UNIX stream edges.
 * @param file Retained socket open file description, or NULL.
 * @return Monotonic transmit wake generation, or zero for other sockets.
 */
uint64_t task_socket_write_generation(const struct task_file *file);
/**
 * @brief Handle Unix socket ioctls with native usercopy and error semantics.
 * @param file Retained Unix socket open file description.
 * @param request FIONREAD, stream SIOCOUTQ (TIOCOUTQ), or FIONBIO.
 * @param address User pointer to the 32-bit output or input flag.
 * @return Zero, a negative Linux errno, or a private usercopy retry status.
 */
int task_socket_ioctl(struct task_file *file, uint64_t request, uint64_t address);
int64_t syscall_socket_dispatch(uint64_t number, uint64_t a0, uint64_t a1,
                                uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
/** @brief Create two resource-backed pipe endpoints with complete failure rollback.
 * @param user_ptr User destination for two int descriptors, checked writable.
 * @return Zero or a negative descriptor/allocation/EFAULT error; execution ownership required.
 */
int syscall_ipc_pipe(uint64_t user_ptr);
int syscall_ipc_pipe2(uint64_t user_ptr, uint64_t flags);
/** @brief Retain the seal state of an anonymous shmem description.
 * @param file Live description under execution ownership, nullable.
 */
void task_shm_retain(struct task_file *file);
/** @brief Release seal state; OFD and VMA inode pins own the backing pages.
 * @param file Retiring description under execution ownership, nullable.
 */
void task_shm_release(struct task_file *file);
/** @brief Attach an owned anonymous tmpfs inode and independent seal state.
 * @param file Fresh description; ownership transfers only on success.
 * @param create_flags Validated Linux MFD flags.
 * @return Zero or negative EINVAL, ENOMEM, ENFILE or backing-store error.
 */
int task_shm_attach(struct task_file *file, uint32_t create_flags);
/** @brief Open an independently positioned OFD for an authorized anonymous path.
 * @param file Fresh unpublished description with validated open flags; no inode/path yet.
 * @param path Caller-held anonymous target; not transferred.
 * @return Zero or negative EINVAL/ENOENT/ENOMEM/ETXTBSY/backing error, without
 * partially attaching resources on failure. Caller checks inode permissions
 * before entry. Execution transaction required. Seals and backing object remain
 * shared; writer leases and offsets belong to each independent OFD.
 */
int task_shm_reopen(struct task_file *file,const struct vfs_path *path);
/** @brief Set the shared anonymous inode's diagnostic memfd label.
 * @param file Attached unpublished shmem OFD under execution ownership.
 * @param name Borrowed kernel-owned basename, required even when empty.
 * @param length Basename byte count, at most NAME_MAX minus the memfd prefix.
 * @return Zero or EINVAL/EBADF; no allocation. This label is never a path lookup
 * target. Independent reopened OFDs inherit it from their shared backing state.
 */
int task_shm_set_name(struct task_file *file,const char *name,size_t length);
/** @brief Change logical size sparsely and revoke pages removed by shrink.
 * @param file Writable shmem description under execution ownership.
 * @param size New nonnegative signed-off_t size in bytes.
 * @return Zero or negative EINVAL, EBADF, EPERM or backing-store error.
 */
int task_shm_truncate(struct task_file *file, uint64_t size);
/** @brief Read bytes or sparse zeros and advance the shared OFD offset.
 * @param file Pinned description under execution ownership.
 * @param buffer Validated destination for length bytes.
 * @param length Maximum byte count.
 * @return Bytes read, zero at EOF, or a negative error.
 */
int task_shm_read(struct task_file *file, void *buffer, uint32_t length);
/** @brief Write sparse pages and preserve partial progress on allocation failure.
 * @param file Pinned writable description under execution ownership.
 * @param buffer Validated source for length bytes.
 * @param length Requested byte count.
 * @return Bytes written or negative EBADF, EFAULT, EFBIG, EPERM or backing error.
 */
int task_shm_write(struct task_file *file, const void *buffer, uint32_t length);
#ifdef CONFIG_SWAP
/** @brief Check the original shmem write extent before a bounded user slice.
 * @param file Pinned shmem OFD. @param length Original provider byte count.
 * @return Zero or EBADF/EPERM/EFBIG, with no data or offset changes.
 * This preserves seal and offset error order when the actual user copy is
 * limited to one resident slice; execution ownership must remain held.
 */
int task_shm_write_admit(struct task_file *file,uint32_t length);
#endif
/** @brief Check memfd mapping seals and restrict later protection upgrades.
 * @param file Pinned shmem description under execution ownership.
 * @param flags Linux MAP flags. @param prot Requested PROT bits.
 * @param max_prot In/out permitted protection mask, nullable.
 * @return Zero or negative EBADF/EPERM; private mappings retain COW semantics.
 */
int task_shm_mmap_check(const struct task_file *file, uint32_t flags, uint32_t prot, uint32_t *max_prot);
/** @brief Read the inode-wide monotonic seal set.
 * @param file Pinned description under execution ownership, nullable.
 * @return Seal mask or negative EINVAL/EBADF.
 */
int64_t task_shm_get_seals(const struct task_file *file);
/** @brief Add seals atomically after access and live shared-mapping checks.
 * @param file Writable shmem description under execution ownership.
 * @param seals Known Linux seal bits to add; existing bits remain set.
 * @return Zero or negative EPERM, EINVAL, EBADF or EBUSY; no change on failure.
 */
int task_shm_add_seals(struct task_file *file, uint32_t seals);
int syscall_fs_owns(uint64_t number);
int64_t syscall_fs_dispatch(uint64_t number, uint64_t a0, uint64_t a1,
                            uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
int syscall_ipc_owns(uint64_t number);
int64_t syscall_ipc_dispatch(uint64_t number, uint64_t a0, uint64_t a1,
                             uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
int syscall_device_owns(uint64_t number, uint64_t a1);
int64_t syscall_device_dispatch(uint64_t number, uint64_t a0, uint64_t a1,
                                uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
int syscall_security_owns(uint64_t number, uint64_t a1);
int64_t syscall_security_dispatch(uint64_t number, uint64_t a0, uint64_t a1,
                                  uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
int proc_lookup(const char *path, struct storage_node *out);
int proc_read(const char *path, uint64_t offset, void *buffer, uint32_t length,
              uint32_t *out_read);
int proc_readlink(const char *path, char *buffer, uint32_t capacity);
/** @brief Read admitted or live descriptor metadata, retaining Linux FD types.
 * @param task Borrowed task. @param fd Descriptor number. @param live Select the
 * live table instead of syscall admission. @param out Required stat output.
 * @return Zero or negative errno. Procfs must authorize access before entry.
 * Execution-owned; no descriptor/graph lock spans provider I/O.
 */
int linux_stat_from_fd(struct task *task,int fd,bool live,struct linux_stat_abi *out);
/** @brief Describe an explicit PTY alias or an implicit controlling terminal.
 * @param endpoint Borrowed alias, nullable. @param implicit_id Fallback PTY ID.
 * @param node Required node output. @param path Static intrinsic-name output.
 * @return Zero or EBADF; no allocation, I/O or ownership transfer.
 */
int task_pty_node_from_endpoint(const struct task_pty_fd *endpoint,uint32_t implicit_id,
                                  struct storage_node *node,const char **path);
/** @brief Acquire a proc FD magic-link target using READ_FSCREDS authorization.
 * @param target Stable target task under the execution transaction, nullable.
 * @param fd Target's descriptor number; resolves its current canonical OFD.
 * @param out Empty output receiving an independent mount/dentry reference.
 * @return Zero or negative EINVAL/ENOENT/EACCES. No pathname text is resolved;
 * the target may be an unlinked file on an unmounted anonymous backend.
 * Authorization precedes descriptor inspection. No graph lock spans callbacks.
 */
int proc_fd_get_path(struct task *target,int fd,struct vfs_path *out);
/**
 * @brief Enumerate generated proc entries using stable numeric process cookies.
 * @param path Borrowed intrinsic proc directory name.
 * @param offset Required in/out cookie, zero to rewind; process cookies outlive slot compaction.
 * @param entry Required writable record, assigned on success.
 * @return One entry, zero EOF, or negative errno. Caller serializes execution
 * and retains the provider; no scheduler lock spans a generated-file callback.
 */
int proc_readdir(const char *path, uint64_t *offset,
                 struct reliefos_dir_entry *entry);
/** @brief Dispatch borrowed raw arguments through the ordinary Linux syscall backends.
 * @param number Linux x86-64 syscall number.
 * @param a0 First raw argument; backend validates any user pointer before access.
 * @param a1 Second raw argument. @param a2 Third raw argument.
 * @param a3 Fourth raw argument. @param a4 Fifth raw argument.
 * @param a5 Sixth raw argument.
 * @return Backend result, negative errno or entry-owned blocking/retry status.
 * Execution-owned task context; no task/file/provider pin escapes this call.
 */
int64_t syscall_dispatch_regs_legacy(uint64_t number, uint64_t a0, uint64_t a1,
                                     uint64_t a2, uint64_t a3, uint64_t a4,
                                     uint64_t a5);
int task_can_allocate_fd(const struct task *task);
struct task_pty_fd *task_pty_fd_for_fd(struct task *task, int fd);
void task_pty_release_entry(struct task_pty_fd *entry);
int task_pty_export_fd(struct task *task, int fd, struct task_pty_fd *out);
int task_pty_import_fd(struct task *task, const struct task_pty_fd *source, uint32_t flags);
void clear_task_file(struct task_file *file);
/** @brief Query/update POSIX or OFD byte-range locks using the syscall OFD pin.
 * @param fd Signed descriptor number. @param command F_*LK or F_OFD_*LK command.
 * @param pointer User native flock input/output, with l_pid=0 for OFD requests.
 * @return Zero, blocking retry token or negative errno, under execution ownership. */
int64_t syscall_record_lock(int fd, uint32_t command, uint64_t pointer);
/** @brief Release a descriptor table's POSIX locks for the closing inode.
 * @param task Execution-owned table owner, nullable.
 * @param descriptor Borrowed closing descriptor/OFD, nullable. Wakes waiters. */
void syscall_record_locks_close(struct task *task, struct task_file *descriptor);
/** @brief Release OFD locks at final description close and wake waiters.
 * @param file Retiring canonical OFD, nullable, under execution ownership. */
void syscall_record_locks_release(struct task_file *file);
/** @brief Cancel a task's pending byte-range lock request.
 * @param task Execution-owned task, nullable. Does not release held locks. */
void syscall_record_lock_cancel(struct task *task);

/** @brief Execute a native realtime clock discipline request.
 * Clock adjustments require initial user namespace CAP_SYS_TIME.
 */
int64_t syscall_adjtimex(int32_t clock, uint64_t address);

/** @brief Check CAP_SYS_MODULE and execute a native driver control request.
 * Check CAP_SYS_MODULE in the initial user namespace.
 */
int64_t syscall_driver_control(uint32_t request, uint64_t address);

/** @brief Execute authorized module operations with copied userspace inputs.
 * @param number Native Linux syscall number: init/delete/finit_module.
 * @param a0 Image/name user address or signed descriptor in the low 32 bits.
 * @param a1 Image length, delete flags or parameters user address.
 * @param a2 Parameters user address or finit flags.
 * @return Linux result/negative errno; execution transaction held by caller.
 * Uses CAP_SYS_MODULE in the initial user namespace.
 */
int64_t syscall_modules(uint64_t number,uint64_t a0,uint64_t a1,uint64_t a2);

/** @brief Check finit_module authority/flags/OFD before allocating its I/O pin.
 * @param fd Linux descriptor number; only its signed low 32 bits are consumed.
 * @param flags Linux finit flags in the low 32 bits.
 * @return Zero or Linux errno, including ENOSYS before task lookup when disabled.
 * Task context under execution ownership; no usercopy, I/O or ref transfer.
 * Uses CAP_SYS_MODULE in the initial user namespace.
 */
int syscall_module_file_prepare(uint64_t fd,uint64_t flags);

/** @brief Retire an ordinary vector when entry registers select a new call.
 * @param task Borrowed execution-owned caller, nullable.
 * @param frame Borrowed syscall frame, nullable; sigreturn preserves state.
 * @return None. Mismatches invoke common queue/drain/OFD cleanup before new
 * descriptor admission. No graph/module lock spans final provider release.
 */
void task_vector_enter(struct task *task,const struct trap_frame *frame);
/** @brief Release one task-owned imported iovec snapshot after I/O quiescence.
 * @param task Execution-owned owner, nullable; stored pointer clears first.
 * @return None. Caller has unlinked queued waits and drained owned storage.
 * This releases metadata only, with no OFD transfer or provider callback.
 */
void task_vector_cancel(struct task *task);
/** @brief Snapshot accepted vector progress before signal cancellation.
 * @param task Borrowed execution-owned owner, nullable.
 * @return Prior completed elements plus current accepted prefix, or zero
 * without a pending vector. No allocation, I/O or ownership change.
 */
uint64_t task_vector_progress(const struct task *task);

#endif

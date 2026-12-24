/*
 * ReliefOS syscall interface: declares syscall dispatch and user ABI helpers.
 * Defines syscall frames, numbers, and kernel entry points for Ring 3.
 */
#ifndef RELIEFNT_SYSCALL_H
#define RELIEFNT_SYSCALL_H

#include <reliefnt/trap.h>
#include <reliefnt/types.h>
#include <linux/syscall.h>
#include <linux/poll.h>
#include <linux/fcntl.h>
#include <linux/eventfd.h>
#include <linux/timerfd.h>
#include <linux/epoll.h>
#include <linux/prctl.h>
#include <linux/membarrier.h>
#include <linux/openat2.h>

struct storage_node;
struct linux_siginfo;

#define LINUX_SYS_INIT_MODULE __NR_init_module
#define LINUX_SYS_DELETE_MODULE __NR_delete_module
#define LINUX_SYS_FINIT_MODULE __NR_finit_module

#define LINUX_SYS_READ __NR_read
#define LINUX_SYS_WRITE __NR_write
#define LINUX_SYS_OPEN __NR_open
#define LINUX_SYS_CLOSE __NR_close
#define LINUX_SYS_PIPE __NR_pipe
#define LINUX_SYS_MSGGET __NR_msgget
#define LINUX_SYS_SEMGET __NR_semget
#define LINUX_SYS_SEMOP __NR_semop
#define LINUX_SYS_SEMCTL __NR_semctl
#define LINUX_SYS_SEMTIMEDOP __NR_semtimedop
#define LINUX_SYS_MSGSND __NR_msgsnd
#define LINUX_SYS_MSGRCV __NR_msgrcv
#define LINUX_SYS_MSGCTL __NR_msgctl
#define LINUX_SYS_SEND __NR_sendto
#define LINUX_SYS_RECV __NR_recvfrom
#define LINUX_SYS_SOCKET __NR_socket
#define LINUX_SYS_CONNECT __NR_connect
#define LINUX_SYS_ACCEPT __NR_accept
#define LINUX_SYS_BIND __NR_bind
#define LINUX_SYS_LISTEN __NR_listen
#define LINUX_SYS_GETSOCKNAME __NR_getsockname
#define LINUX_SYS_GETPEERNAME __NR_getpeername
#define LINUX_SYS_GETSOCKOPT __NR_getsockopt
#define LINUX_SYS_SETSOCKOPT __NR_setsockopt
#define LINUX_SYS_SHUTDOWN __NR_shutdown
#define LINUX_SYS_SENDTO __NR_sendto
#define LINUX_SYS_RECVFROM __NR_recvfrom
#define LINUX_SYS_STAT __NR_stat
#define LINUX_SYS_STATFS __NR_statfs
#define LINUX_SYS_FSTATFS __NR_fstatfs
#define LINUX_SYS_FSTAT __NR_fstat
#define LINUX_SYS_LSEEK __NR_lseek
#define LINUX_SYS_FTRUNCATE __NR_ftruncate
#define LINUX_SYS_MMAP __NR_mmap
#define LINUX_SYS_MREMAP __NR_mremap
#define LINUX_SYS_MLOCK __NR_mlock
#define LINUX_SYS_MUNLOCK __NR_munlock
#define LINUX_SYS_MLOCKALL __NR_mlockall
#define LINUX_SYS_MUNLOCKALL __NR_munlockall
#define LINUX_SYS_MLOCK2 __NR_mlock2
#define LINUX_SYS_BRK __NR_brk
#define LINUX_SYS_SWAPON __NR_swapon
#define LINUX_SYS_SWAPOFF __NR_swapoff
#define LINUX_SYS_MSYNC __NR_msync
#define LINUX_SYS_MINCORE __NR_mincore
#define LINUX_SYS_MADVISE __NR_madvise
#define LINUX_SYS_FADVISE64 __NR_fadvise64
#define LINUX_SYS_READAHEAD __NR_readahead
#define LINUX_SYS_FALLOCATE __NR_fallocate
#define LINUX_SYS_UTIMENSAT __NR_utimensat
#define LINUX_SYS_UTIME __NR_utime
#define LINUX_SYS_UTIMES __NR_utimes
#define LINUX_SYS_FUTIMESAT __NR_futimesat
#define LINUX_SYS_SYNC_FILE_RANGE __NR_sync_file_range
#define LINUX_SYS_SYNC __NR_sync
#define LINUX_SYS_SYNCFS __NR_syncfs
#define LINUX_SYS_MUNMAP __NR_munmap
#define LINUX_SYS_MPROTECT __NR_mprotect
#define LINUX_SYS_IOCTL __NR_ioctl
#define LINUX_SYS_POLL __NR_poll
#define LINUX_SYS_SCHED_YIELD __NR_sched_yield
#define LINUX_SYS_DUP __NR_dup
#define LINUX_SYS_DUP2 __NR_dup2
#define LINUX_SYS_FORK __NR_fork
#define LINUX_SYS_VFORK __NR_vfork
#define LINUX_SYS_GETPID __NR_getpid
#define LINUX_SYS_PAUSE __NR_pause
#define LINUX_SYS_SETPGID __NR_setpgid
#define LINUX_SYS_GETCWD __NR_getcwd
#define LINUX_SYS_CHDIR __NR_chdir
#define LINUX_SYS_CHROOT __NR_chroot
#define LINUX_SYS_RENAME __NR_rename
#define LINUX_SYS_MKDIR __NR_mkdir
#define LINUX_SYS_RMDIR __NR_rmdir
#define LINUX_SYS_UNLINK __NR_unlink
#define LINUX_SYS_FCNTL __NR_fcntl
#define LINUX_SYS_NANOSLEEP __NR_nanosleep
#define LINUX_SYS_ALARM __NR_alarm
#define LINUX_SYS_GETITIMER __NR_getitimer
#define LINUX_SYS_SETITIMER __NR_setitimer
#define LINUX_SYS_TIMER_CREATE __NR_timer_create
#define LINUX_SYS_TIMER_SETTIME __NR_timer_settime
#define LINUX_SYS_TIMER_GETTIME __NR_timer_gettime
#define LINUX_SYS_TIMER_GETOVERRUN __NR_timer_getoverrun
#define LINUX_SYS_TIMER_DELETE __NR_timer_delete
#define LINUX_SYS_RT_SIGTIMEDWAIT __NR_rt_sigtimedwait
#define LINUX_SYS_EVENTFD __NR_eventfd
#define LINUX_SYS_INOTIFY_INIT __NR_inotify_init
#define LINUX_SYS_INOTIFY_INIT1 __NR_inotify_init1
#define LINUX_SYS_INOTIFY_ADD_WATCH __NR_inotify_add_watch
#define LINUX_SYS_INOTIFY_RM_WATCH __NR_inotify_rm_watch
#define LINUX_SYS_SIGNALFD __NR_signalfd
#define LINUX_SYS_SIGNALFD4 __NR_signalfd4
#define LINUX_SYS_PROCESS_VM_READV __NR_process_vm_readv
#define LINUX_SYS_PROCESS_VM_WRITEV __NR_process_vm_writev
#define LINUX_SYS_EVENTFD2 __NR_eventfd2
#define LINUX_SYS_TIMERFD_CREATE __NR_timerfd_create
#define LINUX_SYS_TIMERFD_SETTIME __NR_timerfd_settime
#define LINUX_SYS_TIMERFD_GETTIME __NR_timerfd_gettime
#define LINUX_SYS_EPOLL_CREATE __NR_epoll_create
#define LINUX_SYS_EPOLL_WAIT __NR_epoll_wait
#define LINUX_SYS_EPOLL_CTL __NR_epoll_ctl
#define LINUX_SYS_EPOLL_PWAIT __NR_epoll_pwait
#define LINUX_SYS_EPOLL_CREATE1 __NR_epoll_create1
#define LINUX_SYS_EPOLL_PWAIT2 __NR_epoll_pwait2
#define LINUX_SYS_EXECVE __NR_execve
#define LINUX_SYS_EXECVEAT __NR_execveat
#define LINUX_SYS_EXIT __NR_exit
#define LINUX_SYS_WAIT4 __NR_wait4
#define LINUX_SYS_WAITID __NR_waitid
#define LINUX_SYS_PTRACE __NR_ptrace
#define LINUX_SYS_KILL __NR_kill
#define LINUX_SYS_TKILL __NR_tkill
#define LINUX_SYS_TGKILL __NR_tgkill
#define LINUX_SYS_SENDMMSG __NR_sendmmsg
#define LINUX_SYS_RECVMMSG __NR_recvmmsg
#define LINUX_SYS_RT_SIGQUEUEINFO __NR_rt_sigqueueinfo
#define LINUX_SYS_RT_TGSIGQUEUEINFO __NR_rt_tgsigqueueinfo
#define LINUX_SYS_RT_SIGPENDING __NR_rt_sigpending
#define LINUX_SYS_SIGALTSTACK __NR_sigaltstack
#define LINUX_SYS_GETPPID __NR_getppid
#define LINUX_SYS_GETPGRP __NR_getpgrp
#define LINUX_SYS_SETSID __NR_setsid
#define LINUX_SYS_GETPGID __NR_getpgid
#define LINUX_SYS_GETSID __NR_getsid
#define LINUX_SYS_CAPGET __NR_capget
#define LINUX_SYS_CAPSET __NR_capset
#define LINUX_SYS_GETPRIORITY __NR_getpriority
#define LINUX_SYS_SETPRIORITY __NR_setpriority
#define LINUX_SYS_GETRLIMIT __NR_getrlimit
#define LINUX_SYS_SETRLIMIT __NR_setrlimit
#define LINUX_SYS_OPENAT __NR_openat
#define LINUX_SYS_CLOCK_GETTIME __NR_clock_gettime
#define LINUX_SYS_RT_SIGACTION __NR_rt_sigaction
#define LINUX_SYS_RT_SIGPROCMASK __NR_rt_sigprocmask
#define LINUX_SYS_RT_SIGRETURN __NR_rt_sigreturn
#define LINUX_SYS_RT_SIGSUSPEND __NR_rt_sigsuspend
#define LINUX_SYS_MOUNT __NR_mount
#define LINUX_SYS_UMOUNT2 __NR_umount2
#define LINUX_SYS_SOCKETPAIR __NR_socketpair
#define LINUX_SYS_SENDMSG __NR_sendmsg
#define LINUX_SYS_RECVMSG __NR_recvmsg
#define LINUX_SYS_ACCEPT4 __NR_accept4
#define LINUX_SYS_GETUID __NR_getuid
#define LINUX_SYS_GETGID __NR_getgid
#define LINUX_SYS_GETEUID __NR_geteuid
#define LINUX_SYS_GETEGID __NR_getegid
#define LINUX_SYS_SETUID __NR_setuid
#define LINUX_SYS_SETGID __NR_setgid
#define LINUX_SYS_SETREUID __NR_setreuid
#define LINUX_SYS_SETREGID __NR_setregid
#define LINUX_SYS_SETRESUID __NR_setresuid
#define LINUX_SYS_GETRESUID __NR_getresuid
#define LINUX_SYS_SETRESGID __NR_setresgid
#define LINUX_SYS_GETRESGID __NR_getresgid
#define LINUX_SYS_SETFSUID __NR_setfsuid
#define LINUX_SYS_SETFSGID __NR_setfsgid
#define LINUX_SYS_SCHED_GET_PRIORITY_MAX __NR_sched_get_priority_max
#define LINUX_SYS_SCHED_GET_PRIORITY_MIN __NR_sched_get_priority_min
#define LINUX_SYS_SCHED_GETPARAM __NR_sched_getparam
#define LINUX_SYS_SCHED_GETSCHEDULER __NR_sched_getscheduler
#define LINUX_SYS_SCHED_SETPARAM __NR_sched_setparam
#define LINUX_SYS_SCHED_SETSCHEDULER __NR_sched_setscheduler
#define LINUX_SYS_SCHED_RR_GET_INTERVAL __NR_sched_rr_get_interval
#define LINUX_SYS_SCHED_SETATTR __NR_sched_setattr
#define LINUX_SYS_SCHED_GETATTR __NR_sched_getattr
#define LINUX_SYS_PERSONALITY __NR_personality
#define LINUX_SYS_PRCTL __NR_prctl
#define LINUX_SYS_UNAME __NR_uname
#define LINUX_SYS_SETHOSTNAME __NR_sethostname
#define LINUX_SYS_SETDOMAINNAME __NR_setdomainname
#define LINUX_SYS_MEMBARRIER __NR_membarrier
#define LINUX_SYS_RSEQ __NR_rseq
#define LINUX_SYS_OPENAT2 __NR_openat2
#define LINUX_SYS_MEMFD_CREATE __NR_memfd_create
#define LINUX_SYS_GETTIMEOFDAY __NR_gettimeofday
#define LINUX_SYS_SETTIMEOFDAY __NR_settimeofday
#define LINUX_SYS_CLOCK_SETTIME __NR_clock_settime
#define LINUX_SYS_CHMOD __NR_chmod
#define LINUX_SYS_FCHMOD __NR_fchmod
#define LINUX_SYS_CHOWN __NR_chown
#define LINUX_SYS_FCHOWN __NR_fchown
#define LINUX_SYS_LCHOWN __NR_lchown
#define LINUX_SYS_GETGROUPS __NR_getgroups
#define LINUX_SYS_SETGROUPS __NR_setgroups
#define LINUX_SYS_FCHMODAT2 __NR_fchmodat2
#define LINUX_SYS_FACCESSAT __NR_faccessat
#define LINUX_SYS_FACCESSAT2 __NR_faccessat2
#define LINUX_SYS_SCHED_SETAFFINITY __NR_sched_setaffinity
#define LINUX_SYS_SCHED_GETAFFINITY __NR_sched_getaffinity
#define LINUX_SYS_REBOOT __NR_reboot
#define LINUX_SYS_PIPE2 __NR_pipe2
#define LINUX_SYS_DUP3 __NR_dup3
#define LINUX_SYS_LSTAT __NR_lstat
#define LINUX_SYS_PREAD64 __NR_pread64
#define LINUX_SYS_PWRITE64 __NR_pwrite64
#define LINUX_SYS_READV __NR_readv
#define LINUX_SYS_WRITEV __NR_writev
#define LINUX_SYS_PREADV __NR_preadv
#define LINUX_SYS_PWRITEV __NR_pwritev
#define LINUX_SYS_PREADV2 __NR_preadv2
#define LINUX_SYS_PWRITEV2 __NR_pwritev2
#define LINUX_SYS_ACCESS __NR_access
#define LINUX_SYS_GETDENTS64 __NR_getdents64
#define LINUX_SYS_FCHDIR __NR_fchdir
#define LINUX_SYS_TRUNCATE __NR_truncate
#define LINUX_SYS_FSYNC __NR_fsync
#define LINUX_SYS_FDATASYNC __NR_fdatasync
#define LINUX_SYS_UMASK __NR_umask
#define LINUX_SYS_GETTID __NR_gettid
#define LINUX_SYS_SET_ROBUST_LIST __NR_set_robust_list
#define LINUX_SYS_GET_ROBUST_LIST __NR_get_robust_list
#define LINUX_SYS_ARCH_PRCTL __NR_arch_prctl
#define LINUX_SYS_SET_TID_ADDRESS __NR_set_tid_address
#define LINUX_SYS_EXIT_GROUP __NR_exit_group
#define LINUX_SYS_FUTEX __NR_futex
#define LINUX_SYS_FUTEX_WAKE __NR_futex_wake
#define LINUX_SYS_FUTEX_WAIT __NR_futex_wait
#define LINUX_SYS_FUTEX_REQUEUE __NR_futex_requeue
#define LINUX_SYS_FUTEX_WAITV __NR_futex_waitv
#define LINUX_SYS_CLOCK_GETRES __NR_clock_getres
#define LINUX_SYS_CLOCK_NANOSLEEP __NR_clock_nanosleep
#define LINUX_SYS_GETRANDOM __NR_getrandom
#define LINUX_SYS_TIME __NR_time
#define LINUX_SYS_GETCPU __NR_getcpu
#define LINUX_SYS_CLOSE_RANGE __NR_close_range
#define LINUX_SYS_PRLIMIT64 __NR_prlimit64
#define LINUX_SYS_NEWFSTATAT __NR_newfstatat
#define LINUX_SYS_STATX __NR_statx
#define LINUX_SYS_SENDFILE __NR_sendfile
#define LINUX_SYS_COPY_FILE_RANGE __NR_copy_file_range
#define LINUX_SYS_SPLICE __NR_splice
#define LINUX_SYS_TEE __NR_tee
#define LINUX_SYS_VMSPLICE __NR_vmsplice
#define LINUX_SYS_UNLINKAT __NR_unlinkat
#define LINUX_SYS_RENAMEAT __NR_renameat
#define LINUX_SYS_RENAMEAT2 __NR_renameat2
#define LINUX_SYS_MKDIRAT __NR_mkdirat
#define LINUX_SYS_CREAT __NR_creat
#define LINUX_SYS_GETDENTS __NR_getdents
#define LINUX_SYS_LINK __NR_link
#define LINUX_SYS_SYMLINK __NR_symlink
#define LINUX_SYS_READLINK __NR_readlink
#define LINUX_SYS_LINKAT __NR_linkat
#define LINUX_SYS_SYMLINKAT __NR_symlinkat
#define LINUX_SYS_FCHMODAT __NR_fchmodat
#define LINUX_SYS_FLOCK __NR_flock
#define LINUX_SYS_FCHOWNAT __NR_fchownat
#define LINUX_SYS_READLINKAT __NR_readlinkat
#define LINUX_SYS_PPOLL __NR_ppoll
#define LINUX_SYS_PSELECT6 __NR_pselect6
#define LINUX_SYS_SELECT __NR_select
#define LINUX_SYS_GETRUSAGE __NR_getrusage
#define LINUX_SYS_SYSINFO __NR_sysinfo
#define LINUX_SYS_SYSLOG __NR_syslog
#define LINUX_SYS_TIMES __NR_times
#define LINUX_SYS_CLONE __NR_clone
#define LINUX_SYS_CLONE3 __NR_clone3
#define LINUX_SYS_UNSHARE __NR_unshare

/* Open-status flags are declared by <reliefos/fs.h>, which is included by the
 * storage and descriptor interfaces. Keep only the descriptor flag here. */
#ifndef RELIEFOS_FD_CLOEXEC
#define RELIEFOS_FD_CLOEXEC LINUX_FD_CLOEXEC
#endif

#define RELIEFOS_ENOSYS 38
#define RELIEFOS_EFAULT 14
#define RELIEFOS_EINVAL 22
#define RELIEFOS_ECHILD 10
#define RELIEFOS_ENOENT 2
#define RELIEFOS_ENOMEM 12
#define RELIEFOS_ESRCH 3
#define RELIEFOS_ENFILE 23
#define RELIEFOS_EWOULDBLOCK 11
#define RELIEFOS_EBADF 9
#define RELIEFOS_ENOTDIR 20
#define RELIEFOS_EISDIR 21
#define RELIEFOS_EMFILE 24
#define RELIEFOS_E2BIG 7
#define RELIEFOS_EEXIST 17
#define RELIEFOS_ENOTEMPTY 39
#define RELIEFOS_EPERM 1
#define RELIEFOS_EACCES 13
#define RELIEFOS_EBUSY 16
#define RELIEFOS_ENODEV 19
#define RELIEFOS_EIO 5
#define RELIEFOS_EAGAIN 11
#define RELIEFOS_EPIPE 32
#define RELIEFOS_ENOTTY 25
#define RELIEFOS_ENOSPC 28
#define RELIEFOS_EFBIG 27
#define RELIEFOS_ENOTSUP 95
#define RELIEFOS_EADDRINUSE 98
#define RELIEFOS_EISCONN 106
#define RELIEFOS_EINTR 4
#define RELIEFOS_ESPIPE 29
#define RELIEFOS_ERANGE 34
#include <linux/errno.h>
#define RELIEFOS_EROFS LINUX_EROFS
#define RELIEFOS_ENAMETOOLONG LINUX_ENAMETOOLONG
#define RELIEFOS_EOPNOTSUPP LINUX_EOPNOTSUPP

struct task;

struct syscall_frame {
    uint64_t number;
    uint64_t args[6];
};

/**
 * @brief Set up syscall dispatch tables and register the kernel entry handlers.
 */
void syscall_init(void);
/** @brief Enable opt-in numeric syscall diagnostics for an executable path prefix. */
void syscall_trace_configure(const char *cmdline);
/**
 * @brief Dispatches process identity, groups, signals, priority, limits and TLS.
 * Global system controls use initial user namespace capabilities. Signal,
 * priority and cross-process limit overrides use the target's owning namespace.
 * UID/GID arguments and identity results use the caller's user namespace.
 * Unmapped input IDs fail with EINVAL, preserving optional UINT32_MAX operands.
 * Unmapped output IDs use 65534. setfsuid/setfsgid always return the prior local
 * filesystem identity, including when the requested change is rejected.
 * Generated signal records map the sender's real UID into each receiver's
 * user namespace before enqueue, using 65534 when unmapped.
 * Native arch_prctl gets or sets the caller's FS/GS base; setting GS
 * clears its selector, and getting a base copies it to writable user memory.
 * @param number Normalized syscall selector. @param a0 First ABI argument.
 * @param a1 Second ABI argument. @param a2 Third ABI argument.
 * @param a3 Fourth ABI argument.
 * @return Syscall value, negative errno, or internal retry status.
 * The caller retains execution ownership and validates user buffers on access.
 */
int64_t syscall_process_control(uint64_t number, uint64_t a0, uint64_t a1,
                                uint64_t a2, uint64_t a3);
/**
 * @brief Apply Linux or ReliefNT prctl operations to the execution-owned caller.
 * @param option Unsigned-int operation selector.
 * @param arg2 Operation-specific value or user address checked by the handler.
 * @param arg3 Operation-specific value or reserved zero.
 * @param arg4 Operation-specific value or reserved zero.
 * @param arg5 Operation-specific value or reserved zero.
 * @return Operation result or negative errno; uname selection is task-local.
 */
int64_t syscall_process_prctl(uint64_t option, uint64_t arg2, uint64_t arg3,
                              uint64_t arg4, uint64_t arg5);
/**
 * @brief Execute the syscall described by frame and return its result.
 * @param frame Kernel-owned normalized number/argument snapshot, nullable.
 * @return Backend result, negative errno or ENOSYS for an unknown number.
 * @note Task context; selected implementations validate capabilities and user
 * ranges. The dispatcher does not transfer ownership of the argument snapshot.
 */
int64_t syscall_dispatch(const struct syscall_frame *frame);
/**
 * @brief Run the syscall encoded in the trap frame and update its return registers.
 * Caller has interrupts disabled and holds no execution transaction. Returns
 * the CPU-reserved task with its frame/TLS prepared, or NULL when the caller
 * must run userland_schedule_from_frame() for signals or full scheduling.
 */
struct task *syscall_dispatch_frame(struct trap_frame *frame);
bool ptrace_trap(struct task *task, struct trap_frame *frame);
/** @brief Report a user #DB trap and record its architectural status.
 * @param task Current user task. @param frame Live interrupted registers.
 * @param status Hardware DR6 read and cleared by the #DB dispatcher.
 * @return True when the task entered a ptrace stop.
 */
bool ptrace_debug_trap(struct task *task, struct trap_frame *frame,
                       uint64_t status) __attribute__((weak));
bool ptrace_exec_event(struct task *task);
/** @brief Stop before applying a dequeued signal's disposition.
 * @param task Receiving task retained under execution ownership.
 * @param info Dequeued native siginfo, copied before returning.
 * @return True when a signal-delivery stop was published to the tracer.
 * SIGKILL bypasses this stop. Takes scheduler_lock and notifies after unlock.
 */
bool ptrace_signal_stop(struct task *task,
                         const struct linux_siginfo *info) __attribute__((weak));
/** @brief Publish the parent event and the automatically attached child's stop.
 * @param parent Creating tracee under scheduler_lock.
 * @param child Fully initialized child before either task can run.
 * @param flags Linux clone flags, including the exit signal.
 * @return Internal tracer PID to notify after unlocking, or zero.
 */
uint32_t ptrace_fork_locked(struct task *parent, struct task *child,
                            uint64_t flags) __attribute__((weak));
/** @brief Report vfork completion before the parent's user return.
 * @param parent Parent whose vfork link was cleared under scheduler_lock.
 * @param child Completing child with its PID mapping still intact.
 * @return Internal tracer PID if a new stop is now visible, or zero.
 */
uint32_t ptrace_vfork_done_locked(struct task *parent,
                                  struct task *child) __attribute__((weak));
/** @brief Publish the pre-cleanup Linux exit event of a quiescent tracee.
 * @param task Exiting task with saved registers, under scheduler_lock.
 * @return Internal tracer TID to notify after unlocking, or zero.
 * The caller retains the task's address space and resources until resumption.
 */
uint32_t ptrace_exit_locked(struct task *task) __attribute__((weak));
/** @brief Send the SIGCHLD notification for a published ptrace stop.
 * @param tracer_pid Internal tracer thread ID, or zero for no stop.
 * Caller holds execution ownership without scheduler_lock.
 */
void ptrace_notify_stop(uint32_t tracer_pid) __attribute__((weak));
/**
 * @brief Validate an extensible Linux clone3 request and create its child.
 * @param frame Live parent trap frame, copied into the child with rax zero.
 * @param arguments User clone_args pointer; extensions must be zero.
 * @param size Native size_t length, at least 64 and at most one page.
 * @return Child TID or negative errno; unsupported backends return ENOSYS.
 */
int64_t syscall_clone3(const struct trap_frame *frame, uint64_t arguments, uint64_t size);

/** @brief Prepare clone's actual TID operands before scheduler locking.
 * @param frame Parent registers. @param flags Linux flags and exit signal.
 * @param stack Child stack. @param parent_tid Parent output user address.
 * @param child_tid Child output user address. @param tls Child TLS value.
 * @return Child TID, ordinary errno, or a private prerequisite-wait marker.
 * At the outer execution writer, a short writable lease protects the parent
 * TID pages from fork COW until the scheduler's synchronous store completes.
 */
int64_t syscall_clone_prepared(const struct trap_frame *frame,uint64_t flags,
                               uint64_t stack,uint64_t parent_tid,
                               uint64_t child_tid,uint64_t tls);
/**
 * @brief Resolve a current task's fault under exclusive execution ownership.
 * @param fault_addr Faulting virtual byte address.
 * @param error x86 page-fault error bits.
 * @return One if resolved; zero if not. May perform synchronous backing I/O.
 */
int syscall_handle_user_page_fault(uint64_t fault_addr, uint64_t error);
/** @brief Resolve a current task fault, retaining allocation/backing retry errors.
 * @param fault_addr Faulting address. @param error x86 page-fault flags.
 * @param user_fault True only for a real ring-3 hardware fault.
 * @return One if resolved, zero for ineligible, -ENOMEM for a valid page
 * whose backing or page tables could not be allocated, or -EAGAIN for temporary
 * file-backing contention. The caller must drop fault/loader locks before
 * reclaiming or waiting for storage; no newly allocated frame is retained.
 */
int syscall_handle_user_page_fault_detailed(uint64_t fault_addr, uint64_t error, bool user_fault);
/** @brief Resolve an unshared task's private demand-zero VMA fault.
 * @param task Borrowed live user task under read or exclusive execution ownership.
 * @param fault_addr Faulting virtual byte address.
 * @param error x86 page-fault error bits.
 * @return One if resolved; zero if unsupported or allocation fails. Never
 * performs backing I/O, usercopy or scheduling; caller keeps task/MM alive.
 */
int syscall_handle_private_anon_fault(struct task *task, uint64_t fault_addr, uint64_t error);
/** @brief Validate a private anonymous demand fault without allocating.
 * @param task Current task under reader or writer ownership. @param fault_addr
 * Faulting user byte. @param error x86 page-fault flags.
 * @return True only for an eligible empty private anonymous mapping.
 */
bool syscall_private_anon_fault_eligible(struct task *task, uint64_t fault_addr, uint64_t error);
/* Internal dispatcher result: no ABI layout or exported syscall is changed. */
enum syscall_private_fault_result {
    SYSCALL_PRIVATE_FAULT_UNHANDLED = 0,
    SYSCALL_PRIVATE_FAULT_ANON,
    SYSCALL_PRIVATE_FAULT_RESIDENT,
    SYSCALL_PRIVATE_FAULT_OOM,
};
/** @brief Resolve private mappings and stale translations without backing I/O.
 * @param task Borrowed current user task under read or exclusive execution ownership.
 * @param fault_addr Faulting virtual byte address.
 * @param error x86 user page-fault error bits.
 * @param exclusive True only with the writer held; readers need an unshared MM.
 * @return ANON for demand-zero, RESIDENT for COW, stale translations or cached
 * executable pages, OOM on eligible allocation failure, or UNHANDLED for fallback.
 * Task/fault context with IRQs masked; no usercopy, scheduling, source
 * reference changes or backing/provider callbacks. A retained executable
 * source and the task/MM are kept alive by execution ownership.
 */
enum syscall_private_fault_result syscall_handle_private_page_fault(
    struct task *task, uint64_t fault_addr, uint64_t error, bool exclusive);
int syscall_handle_task_page_fault(struct task *task, uint64_t fault_addr, uint64_t error);
int syscall_page_fault_signal_code(struct task *task, uint64_t address);
void syscall_mm_truncate_file(struct task *task, const struct storage_node *node, uint64_t size);
/** @brief Rearm write notification across aliases selected for writeback. */
void syscall_mm_writeprotect_file(uint32_t volume, const struct storage_node *node,
                                 uint64_t start, uint64_t end);
int64_t syscall_poll(uint64_t fds_ptr, uint64_t count, int64_t timeout_ms);
int64_t syscall_linux_signal(uint64_t number, uint64_t signal_number,
                             uint64_t action_ptr, uint64_t old_action_ptr,
                             uint64_t mask_ptr, uint64_t sigset_size);
int64_t syscall_mm_mmap(uint64_t addr, uint64_t len, uint64_t prot,
                        uint64_t flags, uint64_t fd, uint64_t offset);
int64_t syscall_mm_mremap(uint64_t old_addr, uint64_t old_len, uint64_t new_len,
                          uint64_t flags, uint64_t new_addr);
/** @brief Lock a rounded user range with Linux memlock admission.
 * @param addr First byte. @param len Bytes. @param flags Low 32-bit mlock2 flags.
 * @return Zero or negative errno.
 */
int64_t syscall_mm_mlock(uint64_t addr, uint64_t len, uint64_t flags);
/** @brief Unlock a rounded user range.
 * @param addr First byte. @param len Bytes. @return Zero or negative errno.
 */
int64_t syscall_mm_munlock(uint64_t addr, uint64_t len);
/** @brief Set current and future lock policy for the shared MM.
 * @param flags Low 32-bit Linux MCL flags. @return Zero or negative errno.
 * A memlock quota override requires CAP_IPC_LOCK in the initial user namespace.
 */
int64_t syscall_mm_mlockall(uint64_t flags);
/** @brief Clear current and future lock policy. @return Zero or negative errno. */
int64_t syscall_mm_munlockall(void);
/** @brief Activate a swap area after Linux flag-width and capability checks.
 * @param user_path User pathname. @param flags Raw syscall-register flags.
 * @return Zero or negative errno; disabled builds return -ENOSYS.
 * The caller must hold CAP_SYS_ADMIN in the initial user namespace.
 */
int64_t syscall_mm_swapon(uint64_t user_path,uint64_t flags);
/** @brief Deactivate a swap area after the Linux capability check.
 * @param user_path User pathname. @return Zero or negative errno.
 * The caller must hold CAP_SYS_ADMIN in the initial user namespace.
 */
int64_t syscall_mm_swapoff(uint64_t user_path);
int64_t syscall_mm_brk(uint64_t requested);
int64_t syscall_mm_mprotect(uint64_t addr, uint64_t len, uint64_t prot);
int64_t syscall_mm_munmap(uint64_t addr, uint64_t len);
int64_t syscall_mm_msync(uint64_t addr, uint64_t len, uint64_t flags);
/** @brief Snapshot PTE or backing-cache residency into a user vector.
 * @param addr Aligned start. @param len Bytes. @param vec User output vector.
 * @return Zero or negative errno.
 */
int64_t syscall_mm_mincore(uint64_t addr, uint64_t len, uint64_t vec);
/** @brief Apply supported advice to a user interval.
 * @param addr Aligned start. @param len Bytes. @param advice Low 32-bit hint.
 * @return Zero or negative errno; mapped portions around holes may be changed.
 */
int64_t syscall_mm_madvise(uint64_t addr, uint64_t len, uint64_t advice);
/**
 * @brief Close and free every file descriptor still open in task.
 */
void syscall_release_task_files(struct task *task);
void syscall_record_lock_cancel(struct task *task);
/**
 * @brief Retains shared descriptor backing objects after a task-table fork copy.
 * @param parent Source task whose descriptor entries were copied.
 * @param child Fork child containing the copied descriptor entries.
 * @return Zero on success or a negative errno-style failure.
 */
int syscall_clone_task_files(const struct task *parent, struct task *child);
int syscall_unshare_task_files(struct task *task);
uint64_t task_socket_cancel_receive(struct task *task);
/** @brief Cancel the calling task's pending syscall-owned resources.
 * @param task Owner under execution ownership, nullable.
 * Retires copied lookup inputs and retained root/dirfd paths, module snapshots,
 * OFD/PTY pins and pending subsystem operations. Detaches ownership before final
 * release; backend callbacks may perform I/O without scheduler/graph/module
 * spinlocks. Signals, exit, call replacement and final return use this path.
 */
void task_release_syscall_file(struct task *task);
/**
 * @brief Closes all explicitly marked close-on-exec descriptors.
 * @param task Process replacing its image through execve.
 */
void syscall_close_cloexec_files(struct task *task);
int syscall_inherit_task_fds(struct task *parent, struct task *child,
                             int stdin_fd, int stdout_fd, int stderr_fd);

/** @brief Populate initial exec stack pages before replacing the old address space.
 * @param task Prepared task with a private address space and inherited rlimits.
 * @param low Page-aligned lowest address occupied by exec data.
 * @return Zero, -E2BIG for the stack limit, or -ENOMEM for AS/allocation limits.
 */
int syscall_mm_prepare_exec_stack(struct task *task, uint64_t low);

#endif

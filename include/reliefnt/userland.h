/*
 * ReliefOS userland interface: declares process-image and userspace services.
 * Coordinates executable loading, launch arguments, and user task startup.
 */
#ifndef RELIEFNT_USERLAND_H
#define RELIEFNT_USERLAND_H

#include <reliefos/fs_abi.h>
#include <reliefos/auth_abi.h>
#include <reliefnt/multiboot2.h>
#include <reliefnt/trap.h>
#include <reliefnt/types.h>

struct task;
struct storage_node;
struct vfs_path;

/* Serialize executable and lazy file-backed page loading.  The storage
 * backend and ELF parser both contain shared state and are not reentrant. */
void userland_loader_lock(uint64_t *flags);
void userland_loader_unlock(uint64_t flags);

/**
 * @brief Set up userspace support and prepare the first user process from boot info.
 */
void userland_init(const struct boot_info *boot);
void userland_enter_first(void) __attribute__((noreturn));
/**
 * @brief Terminate the current user task and let the scheduler own the single exit log event.
 * @param code Process exit status passed to the scheduler.
 */
void userland_process_exit(uint64_t code);
/**
 * @brief Replaces the current process image while preserving its PID and process attributes.
 * @param image Borrowed actual executable path retaining its provider.
 * @param execfn Original executable filename for AT_EXECFN.
 * @param argc Number of kernel-copied argv entries.
 * @param argv Kernel-owned argv pointers into data.
 * @param envc Number of kernel-copied envp entries.
 * @param envp Kernel-owned envp pointers into data.
 * @param data Packed NUL-terminated argument and environment strings.
 * @param data_len Number of valid data bytes.
 * @return Zero on success, or negative errno with the old image intact.
 * Caller owns execution; temporary MM and filesystem state retire on failure.
 * Interpreter lookup uses the original task and its syscall retry scope.
 * Diagnostic names never reopen the image or authorize metadata callbacks.
 */
int userland_exec_current_path(const struct vfs_path *image,const char *execfn,
                               uint32_t argc, char *const argv[],
                               uint32_t envc, char *const envp[],
                               const char *data, uint32_t data_len);
/** @brief Resume a committed exec only from the scheduler gate.
 * @param task Owner of the prepared image. @return Zero after commit, private
 * wait while cleanup progresses, or private fatal result on process exit.
 */
int userland_exec_continue(struct task *task);
/** @brief Detach and discard a prepared exec image at cancellation/exit.
 * @param task Owner; an absent image is a no-op. Execution ownership required.
 */
void userland_exec_cancel(struct task *task);
/**
 * @brief Spawn a new process from path; returns the child pid or a negative error.
 */
int64_t userland_spawn_path(const char *path);
/**
 * @brief Spawn path attached to pty_id; returns the child pid or a negative error.
 */
int64_t userland_spawn_path_with_pty(const char *path, uint32_t pty_id);
/**
 * @brief Spawn path with argv/envp and optional pty_id; returns child pid or error.
 */
int64_t userland_spawn_path_argv(const char *path,
                                 const char *const argv[],
                                 const char *const envp[],
                                  uint32_t pty_id);
/**
 * @brief Spawns a user process with caller-selected standard descriptors.
 * @param path NUL-terminated executable path in ReliefOS Unix syntax.
 * @param argv Optional NUL-terminated argument vector copied to the child.
 * @param envp Optional NUL-terminated environment vector copied to the child.
 * @param pty_id Active PTY inherited by the child.
 * @param stdin_fd Descriptor assigned to child standard input.
 * @param stdout_fd Descriptor assigned to child standard output.
 * @param stderr_fd Descriptor assigned to child standard error.
 * @return Positive child PID on success or a negative errno value on failure.
 */
int64_t userland_spawn_path_argv_with_fds(const char *path,
                                          const char *const argv[],
                                          const char *const envp[],
                                          uint32_t pty_id,
                                          int stdin_fd, int stdout_fd,
                                          int stderr_fd);
/**
 * @brief Spawn path with argv/envp running as user/session; returns child pid or error.
 */
int64_t userland_spawn_path_argv_for_user(const char *path,
                                          const char *const argv[],
                                          const char *const envp[],
                                          uint32_t parent_pid,
                                          const struct reliefos_user_info *user,
                                          uint32_t session_id);
/**
 * @brief Return the boot loader kernel command line captured at init time.
 * @return NUL-terminated raw command line backing /proc/cmdline; never NULL,
 * an empty string when the Multiboot2 info carried none.
 */
const char *userland_boot_cmdline(void);
struct task *userland_schedule_from_frame(struct trap_frame *frame);
/** @brief Schedule an acknowledged PIT/AP timer return from Ring 3.
 * @param frame Actual interrupted user frame. @return Selected task.
 * Only the timer IRQ entry may call this boundary.
 */
struct task *userland_schedule_from_timer(struct trap_frame *frame);

#endif

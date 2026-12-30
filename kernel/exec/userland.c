/*
 * ReliefOS userland launcher: prepares process images, stacks, and arguments.
 * Creates user tasks, maps executables, and enters the Ring-3 scheduler path.
 */
#include <linux/spinlock.h>
#include <reliefnt/arch.h>
#include <linux/fdtable.h>
#include <reliefnt/coredump.h>
#include <reliefnt/console.h>
#include <reliefnt/elf.h>
#include <reliefnt/kernel.h>
#include <reliefnt/mm.h>
#include <reliefnt/memory_pressure.h>
#include <reliefnt/memcg.h>
#include <reliefnt/random.h>
#include <reliefnt/sched.h>
#include <linux/futex.h>
#include <reliefnt/proc_stats.h>
#include <reliefnt/storage.h>
#include <reliefnt/swap.h>
#ifdef CONFIG_SWAP
#include <reliefnt/swap_internal.h>
#endif
#include <reliefnt/time.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/lock.h>
#include <reliefnt/lock_profile.h>
#include <reliefnt/smp.h>
#include <reliefnt/userland.h>
#include <reliefnt/vdso.h>
#include <reliefnt/permissions.h>
#include <linux/user_namespace.h>
#include <reliefnt/net.h>
#include <reliefnt/mount.h>
#include <reliefnt/deferred.h>
#include <reliefnt/kthread.h>
#include "pending.h"
#include "../init/init_program.h"
#include "../../fs/initramfs/boot.h"
#include <linux/capability.h>
#include <linux/securebits.h>
#include <linux/mount.h>

#define USER_STACK_TOP (RELIEFNT_USER_TOP - 0x1000ULL)
#define EXEC_STACK_ALIGN 16ULL
#define SCHED_IDLE_SERVICE_STACK_BYTES (16u * 1024u)

static uint8_t sched_idle_service_stacks[SMP_MAX_CPUS]
    [SCHED_IDLE_SERVICE_STACK_BYTES] __attribute__((aligned(16)));

struct sched_idle_service_state {
    uint64_t execution_flags;
};

/**
 * @brief Wait on the scheduler-owned ring-0 stack, then perform bounded maintenance.
 * @param opaque Scheduler idle state containing execution-lock IRQ flags.
 * @note Called with execution ownership held. The wait releases ownership;
 *       maintenance runs after reacquisition, recorded separately from the
 *       entry that originally brought this CPU to the idle loop.
 */
static void sched_idle_service_wait(void *opaque)
{
    struct sched_idle_service_state *state = opaque;
    kernel_execution_unlock_irqrestore(state->execution_flags);
    __asm__ volatile("sti; hlt; cli" ::: "memory");
    kernel_execution_lock_scoped_irqsave(&state->execution_flags, LOCK_SCOPE_SCHED_IDLE);
    if(kthread_runnable())kernel_deferred_run();
}

/**
 * @brief Dispatch retained kernel contexts from the scheduler-owned service stack.
 * @param opaque Unused stack-call context.
 * @note Caller holds kernel execution ownership; network polling stays out of
 *       the timer's device-IRQ top half.
 */
static void sched_deferred_maintenance(void *opaque)
{
    (void)opaque;
    kernel_deferred_run();
}

/**
 * @brief Switch to the scheduler-owned dispatcher stack for runnable kernel threads.
 * @note Caller holds kernel execution ownership; an idle queue performs no
 *       stack switch and never scans optional service registries.
 */
static void sched_run_deferred_maintenance(void)
{
    uint32_t cpu;
    void *stack_top;
    if (!kthread_runnable()) return;
    cpu = smp_current_cpu();
    if (cpu >= SMP_MAX_CPUS) cpu = 0;
    stack_top = &sched_idle_service_stacks[cpu][SCHED_IDLE_SERVICE_STACK_BYTES];
    arch_call_on_stack(stack_top, sched_deferred_maintenance, 0);
}

/** @brief Execute one pressure batch on the existing per-CPU service stack.
 * @param opaque Unused NULL callback argument. The sole outer writer remains
 * held until this synchronous callback returns to the original stack.
 */
static void sched_pressure_maintenance(void *opaque)
{ (void)opaque; memory_pressure_poll(16); }

/** @brief Admit only an acknowledged live user timer-return consumer.
 * @param frame Borrowed interrupted frame, nullable. Caller owns the outer
 * writer; no storage owner or current-MM reclaim is admitted in the callback.
 */
static void sched_run_pressure_maintenance(struct trap_frame *frame)
{
    struct task_struct *current = sched_current_task();
    if (!frame || (frame->cs & 3u) != 3u || !current ||
        current->kind != TASK_KIND_USER || current->state != TASK_RUNNING ||
        !current->pid || current->pid != sched_current_pid() ||
        !kernel_execution_is_outermost()) return;
#ifdef CONFIG_SWAP
    if (swap_storage_busy()) return;
#endif
    uint32_t cpu = smp_current_cpu();
    if (cpu >= SMP_MAX_CPUS) return;
    void *stack_top = &sched_idle_service_stacks[cpu][SCHED_IDLE_SERVICE_STACK_BYTES];
    arch_call_on_stack(stack_top, sched_pressure_maintenance, NULL);
}

/* Internal boot/service launch requests remain small; execve uses heap-sized vectors. */
#define KERNEL_LAUNCH_ARG_MAX 1024u
#define KERNEL_LAUNCH_ENV_MAX 128u
#define KERNEL_LAUNCH_DATA_MAX 32768u

struct exec_launch {
    uint32_t argc;
    uint32_t envc;
    uint32_t data_len;
    const char *argv[KERNEL_LAUNCH_ARG_MAX + 1];
    const char *envp[KERNEL_LAUNCH_ENV_MAX + 1];
    char data[KERNEL_LAUNCH_DATA_MAX];
};

static uint32_t init_pid;
/* Boot loader command line captured at init for the /proc/cmdline mechanism. */
static const char *boot_cmdline;
/* elf.c keeps a bounded header scratch buffer and ASLR state at file scope.
 * Serialize lazy image construction so APs cannot overwrite that state while
 * the BSP (or another AP) is mapping a different executable. */
static DEFINE_RAW_SPINLOCK(image_load_lock);

void userland_loader_lock(uint64_t *flags)
{
    /* ELF header probing uses one scratch buffer, but loading may perform
     * storage IO. Preserve interrupt delivery while waiting for the scratch
     * buffer so AP timers continue to account progress. */
    __asm__ volatile("pushfq; popq %0" : "=r"(*flags) : : "memory");
    raw_spin_lock(&image_load_lock);
}

void userland_loader_unlock(uint64_t flags)
{
    raw_spin_unlock(&image_load_lock);
    local_irq_restore(flags);
}

/**
 * @brief Copy src into dst up to dst_len-1 chars, always NUL-terminating dst.
 */
static void copy_text(char *dst, uint32_t dst_len, const char *src)
{
    uint32_t i = 0;
    if (!dst || dst_len == 0) {
        return;
    }
    if (src) {
        while (i + 1 < dst_len && src[i]) {
            dst[i] = src[i];
            ++i;
        }
    }
    dst[i] = 0;
}

/**
 * @brief Copy the final path component (after the last '/') into dst.
 */
static void task_name_from_path(const char *path, char *dst, uint32_t dst_len)
{
    const char *name = path;
    if (!path) {
        copy_text(dst, dst_len, "");
        return;
    }
    for (const char *p = path; *p; ++p) {
        if (*p == '/') {
            name = p + 1;
        }
    }
    copy_text(dst, dst_len, name);
}

/**
 * @brief Free the page-backed buffer allocated for a loaded executable image.
 * @param image Owned kernel alias returned by the image loader, nullable.
 * @param image_len Allocation size in bytes; zero requires no release.
 */
static void free_image_buffer(const void *image, size_t image_len)
{
    uint32_t pages;
    if (!image || !image_len) {
        return;
    }
    pages = (uint32_t)((image_len + 4095ULL) / 4096ULL);
    mm_free_pages(mm_virt_to_phys(image), pages);
}

/**
 * @brief Pack a NUL-terminated argv/envp array into the shared data buffer and record pointers into dst; returns the entry count, or 0xffffffff on overflow.
 */
static uint32_t copy_exec_vector(char *dst[], uint32_t dst_cap,
                                 const char *const src[], char *data,
                                 uint32_t data_cap, uint32_t *data_len)
{
    uint32_t count = 0;
    if (!dst || !dst_cap || !data || !data_len) {
        return 0;
    }
    if (src) {
        while (src[count] && count + 1 < dst_cap) {
            uint32_t start = *data_len;
            uint32_t len = 0;
            while (src[count][len]) {
                if (*data_len + len + 1 >= data_cap) {
                    return 0xffffffffu;
                }
                data[*data_len + len] = src[count][len];
                ++len;
            }
            data[*data_len + len] = 0;
            dst[count] = data + start;
            *data_len += len + 1;
            ++count;
        }
        if (src[count]) {
            return 0xffffffffu;
        }
    }
    dst[count] = 0;
    return count;
}

/**
 * @brief Populate launch with the packed argv/envp for path; returns 0, or a negative errno (-22 no path, -7 overflow).
 */
static int build_exec_launch(struct exec_launch *launch, const char *path,
                             const char *const argv[], const char *const envp[])
{
    uint32_t data_len = 0;
    uint32_t argc;
    uint32_t envc;
    if (!launch || !path || !path[0]) {
        return -22;
    }
    for (uint32_t i = 0; i < KERNEL_LAUNCH_ARG_MAX + 1; ++i) {
        launch->argv[i] = 0;
    }
    for (uint32_t i = 0; i < KERNEL_LAUNCH_ENV_MAX + 1; ++i) {
        launch->envp[i] = 0;
    }
    if (!argv || !argv[0]) {
        argv = (const char *const[]){path, 0};
    }
    argc = copy_exec_vector((char **)launch->argv, KERNEL_LAUNCH_ARG_MAX + 1,
                            argv, launch->data, sizeof(launch->data), &data_len);
    if (argc == 0xffffffffu) {
        return -7;
    }
    envc = copy_exec_vector((char **)launch->envp, KERNEL_LAUNCH_ENV_MAX + 1,
                            envp, launch->data, sizeof(launch->data), &data_len);
    if (envc == 0xffffffffu) {
        return -7;
    }
    launch->argc = argc;
    launch->envc = envc;
    launch->data_len = data_len;
    return 0;
}

/**
 * @brief Return a kernel pointer to the physical page backing vaddr, or NULL if unmapped.
 * @param as Pinned address space under execution ownership.
 * @param vaddr User address, including its offset within the page.
 * @return Borrowed CPU alias valid while the backing page remains pinned, or NULL.
 */
static void *user_ptr_for_phys(const struct mm_struct *as, uint64_t vaddr)
{
    uint64_t phys = address_space_user_page_phys(as, vaddr);
    uint8_t *base;
    if (!phys) {
        return 0;
    }
    base = (uint8_t *)mm_phys_to_virt(phys);
    return base ? base + (vaddr & 0xfffULL) : NULL;
}

/**
 * @brief Write value into the address space at vaddr byte by byte; returns 0, or -12 on an unmapped page.
 */
static int write_user_u64(const struct mm_struct *as, uint64_t vaddr, uint64_t value)
{
    for (uint32_t i = 0; i < sizeof(value); ++i) {
        uint8_t *dst = (uint8_t *)user_ptr_for_phys(as, vaddr + i);
        if (!dst) {
            return -12;
        }
        *dst = (uint8_t)((value >> (i * 8)) & 0xffu);
    }
    return 0;
}

/**
 * @brief Build the initial ELF stack and entry registers for a staged image.
 * @param task Unpublished task receiving stack pages and the initial frame.
 * @param execfn Original name for AT_EXECFN, or NULL to use the task path.
 * @param vdso_ehdr Mapped vDSO ELF header address, or zero when absent.
 * @return Zero or negative stack budget/mapping errno. Native ELF starts with
 * no loader finalizer in RDX.
 * UID/GID auxv entries use the image's user namespace and overflow identity.
 * Secure-exec decisions retain the stored global identities. The shared MM
 * retains the initial stack extent and entry SP for its procfs views.
 */
static int prepare_user_exec_stack(struct task_struct *task, const char *execfn, uint64_t vdso_ehdr)
{
    uint64_t sp;
    uint64_t argc_base;
    uint64_t argv_base;
    uint64_t envp_base;
    uint64_t auxv_base;
    uint64_t random_base;
    uint64_t strings_base;
    uint64_t execfn_base;
    uint32_t argc;
    size_t path_len;
    uint64_t argv_bytes;
    uint64_t envp_bytes;
    enum { auxv_count = 17 };
    const uint64_t auxv_bytes = auxv_count * 2 * sizeof(uint64_t);
    enum {
        AT_NULL = 0,
        AT_PHDR = 3,
        AT_PHENT = 4,
        AT_PHNUM = 5,
        AT_PAGESZ = 6,
        AT_BASE = 7,
        AT_ENTRY = 9,
        AT_UID = 11,
        AT_EUID = 12,
        AT_GID = 13,
        AT_EGID = 14,
        AT_SECURE = 23,
        AT_RANDOM = 25,
        AT_RSEQ_FEATURE_SIZE = 27,
        AT_RSEQ_ALIGN = 28,
        AT_EXECFN = 31,
        AT_SYSINFO_EHDR = 33,
    };
    if (!task) {
        return -22;
    }
    sp = task->stack_top;
    argc = task->exec_argc ? task->exec_argc : 1;
    if (!execfn) execfn = task->path;
    path_len = __builtin_strlen(execfn);
    strings_base = (sp - task->exec_data_len - path_len - 2) & ~(EXEC_STACK_ALIGN - 1ULL);
    execfn_base = strings_base + task->exec_data_len;
    random_base = (strings_base - 16ULL) & ~(EXEC_STACK_ALIGN - 1ULL);
    envp_bytes = (uint64_t)(task->exec_envc + 1) * sizeof(uint64_t);
    argv_bytes = (uint64_t)(argc + 1) * sizeof(uint64_t);
    /* Align the entire vector once. Linux crt scans consecutive words. */
    argc_base = (random_base - auxv_bytes - envp_bytes - argv_bytes - sizeof(uint64_t)) &
                ~(EXEC_STACK_ALIGN - 1ULL);
    argv_base = argc_base + sizeof(uint64_t);
    envp_base = argv_base + argv_bytes;
    auxv_base = envp_base + envp_bytes;
    uint64_t vector_bytes = ((uint64_t)argc + task->exec_envc) * sizeof(uint64_t);
    uint32_t argument_limit = sched_exec_argument_limit(sched_task_limits(task)->stack.rlim_cur);
    if (vector_bytes + task->exec_data_len + path_len + 1 + !task->exec_argc > argument_limit)
        return -7;
    int stack_ret = syscall_mm_prepare_exec_stack(task, argc_base & ~4095ULL);
    if (stack_ret < 0) return stack_ret;

    for (uint32_t i = 0; i < task->exec_data_len; ++i) {
        char *dst = (char *)user_ptr_for_phys(sched_task_as(task), strings_base + i);
        if (!dst) {
            return -12;
        }
        *dst = task->exec_data[i];
    }

    for (size_t i = 0; i < path_len + 2; ++i) {
        char *dst = (char *)user_ptr_for_phys(sched_task_as(task), execfn_base + i);
        if (!dst) return -12;
        *dst = i < path_len ? execfn[i] : 0;
    }
    /* Linux supplies an empty argv[0] when execve receives an empty vector. */
    if (!task->exec_argc &&
        write_user_u64(sched_task_as(task), argv_base, execfn_base + path_len + 1) < 0) return -12;

    for (uint32_t i = 0; i < task->exec_argc; ++i) {
        uintptr_t ptr = (uintptr_t)task->exec_argv[i];
        uintptr_t data_begin = (uintptr_t)task->exec_data;
        uintptr_t data_end = data_begin + task->exec_data_len;
        if (!task->exec_argv[i] || ptr < data_begin || ptr >= data_end) {
            return -22;
        }
        uint64_t offset = (uint64_t)(ptr - data_begin);
        if (write_user_u64(sched_task_as(task), argv_base + (uint64_t)i * sizeof(uint64_t),
                           strings_base + offset) < 0) {
            return -12;
        }
    }
    if (write_user_u64(sched_task_as(task), argv_base + (uint64_t)argc * sizeof(uint64_t), 0) < 0) {
        return -12;
    }
    for (uint32_t i = 0; i < task->exec_envc; ++i) {
        uintptr_t ptr = (uintptr_t)task->exec_envp[i];
        uintptr_t data_begin = (uintptr_t)task->exec_data;
        uintptr_t data_end = data_begin + task->exec_data_len;
        if (!task->exec_envp[i] || ptr < data_begin || ptr >= data_end) {
            return -22;
        }
        uint64_t offset = (uint64_t)(ptr - data_begin);
        if (write_user_u64(sched_task_as(task), envp_base + (uint64_t)i * sizeof(uint64_t),
                           strings_base + offset) < 0) {
            return -12;
        }
    }
    if (write_user_u64(sched_task_as(task), envp_base + (uint64_t)task->exec_envc * sizeof(uint64_t), 0) < 0) {
        return -12;
    }

    for (uint32_t i = 0; i < 16; ++i) {
        uint8_t *dst = (uint8_t *)user_ptr_for_phys(sched_task_as(task), random_base + i);
        if (!dst) return -12;
        *dst = task->dynamic_launch.random[i];
    }
    {
        uint64_t auxv[auxv_count * 2] = {
            AT_PHDR, task->dynamic_launch.main_phdr,
            AT_PHENT, 56,
            AT_PHNUM, task->exec_phnum,
            AT_PAGESZ, 4096,
            AT_BASE, task->dynamic_launch.interp_base,
            AT_ENTRY, task->dynamic_launch.main_entry,
            AT_UID, user_namespace_id_from_kernel_munged(task->user_ns, false, task->uid),
            AT_EUID, user_namespace_id_from_kernel_munged(task->user_ns, false, task->euid),
            AT_GID, user_namespace_id_from_kernel_munged(task->user_ns, true, task->gid),
            AT_EGID, user_namespace_id_from_kernel_munged(task->user_ns, true, task->egid),
            AT_SECURE, task->secure_exec || task->uid != task->euid || task->gid != task->egid,
            AT_RANDOM, random_base,
            AT_RSEQ_FEATURE_SIZE, 32,
            AT_RSEQ_ALIGN, 32,
            AT_EXECFN, execfn_base,
            AT_SYSINFO_EHDR, vdso_ehdr,
            AT_NULL, 0,
        };
        __builtin_memcpy(sched_task_mm(task)->saved_auxv, auxv, sizeof(auxv));
        sched_task_mm(task)->saved_auxv_bytes = sizeof(auxv);
        for (uint32_t i = 0; i < sizeof(auxv) / sizeof(auxv[0]); ++i) {
            if (write_user_u64(sched_task_as(task), auxv_base + (uint64_t)i * sizeof(uint64_t), auxv[i]) < 0) {
                return -12;
            }
        }
    }
    if (write_user_u64(sched_task_as(task), argc_base, argc) < 0) return -12;

    struct task_address_space_state *mm=sched_task_mm(task);
    mm->arg_start=task->exec_argc? strings_base+(uint64_t)(task->exec_argv[0]-task->exec_data):execfn_base+path_len+1;
    mm->arg_end=task->exec_argc? strings_base+(uint64_t)(task->exec_argv[task->exec_argc-1]-task->exec_data)+
        __builtin_strlen(task->exec_argv[task->exec_argc-1])+1:mm->arg_start+1;
    mm->env_start=task->exec_envc?strings_base+(uint64_t)(task->exec_envp[0]-task->exec_data):mm->arg_end;
    mm->env_end=task->exec_envc?strings_base+(uint64_t)(task->exec_envp[task->exec_envc-1]-task->exec_data)+
        __builtin_strlen(task->exec_envp[task->exec_envc-1])+1:mm->env_start;
    mm->initial_stack_top = task->stack_top;
    mm->initial_stack_low = task->stack_low;
    mm->initial_stack_pointer = argc_base;
    task->frame.rsp = argc_base;
    task->frame.rdi = argc;
    task->frame.rsi = argv_base;
    /* A native CRT treats RDX as the dynamic loader's optional finalizer. */
    task->frame.rdx = 0;
    task->frame.r8 = 0;
    return 0;
}

/** @brief Derive exec credentials from the retained main image inode.
 * @param next Prepared task with an owned executable path and inode reference.
 * @param old Borrowed previous credentials, stable under execution ownership.
 * @return Zero or metadata/unsupported errno; applies set-ID, nosuid,
 * shared-filesystem, capability, secure-exec and dumpability rules. No
 * diagnostic pathname lookup or graph/module lock spans metadata callbacks.
 * Stored IDs remain global. Set-ID requires both file ownership IDs to be
 * mapped in the image's user namespace, whose UID zero defines root.
 */
static int userland_prepare_exec_credentials(struct task_struct *next, const struct task_struct *old)
{
    struct reliefos_permissions file;
    const struct path *image=&sched_task_mm(next)->executable_path;
    int ret = vfs_path_permissions(image,&file,false);
    if (ret < 0) return ret;
    uint64_t mount_flags=vfs_path_mount_flags(image);
    /* bprm_fill_uid reads the held ELF inode under the execution/storage lock.
     * An interpreter's set-ID bits never replace the main ELF's authority. */
    if (!old->no_new_privs && !(mount_flags & MS_NOSUID) &&
        user_namespace_id_from_kernel(next->user_ns, false, file.uid) != UINT32_MAX &&
        user_namespace_id_from_kernel(next->user_ns, true, file.gid) != UINT32_MAX) {
        if ((file.mode & 06000) && !sched_task_mm(next)->executable_inode) return -95;
        if (file.mode & 04000) next->euid = file.uid;
        if ((file.mode & 02010) == 02010) next->egid = file.gid;
    }
    /* Linux commoncap.c:cap_bprm_creds_from_file, without file capabilities. */
    uint32_t root = user_namespace_id_to_kernel(next->user_ns, false, 0);
    bool effective = !(old->securebits & SECBIT_NOROOT) && next->euid == root;
    bool setid = next->euid != old->uid || next->egid != old->gid;
    uint64_t permitted = 0;
    if (!(old->securebits & SECBIT_NOROOT) && (next->uid == root || next->euid == root))
        permitted = old->cap_bset | old->cap_inheritable;
    /* A separate CLONE_FS holder can modify the new image's cwd/root. The
     * execution gate serializes this check through the start of sibling
     * retirement, after which siblings cannot create a new external holder. */
    if ((setid || (permitted & ~old->cap_permitted)) &&
        (old->no_new_privs || sched_task_fs_shared_outside_group(old))) {
        if (old->no_new_privs || !(old->cap_effective & (1ULL << CAP_SETUID))) {
            next->euid = next->uid;
            next->egid = next->gid;
        }
        permitted &= old->cap_permitted;
    }
    next->suid = next->fsuid = next->euid;
    next->sgid = next->fsgid = next->egid;
    if (setid) next->cap_ambient = 0;
    next->cap_permitted = permitted | next->cap_ambient;
    next->cap_effective = effective ? next->cap_permitted : next->cap_ambient;
    next->securebits &= ~SECBIT_KEEP_CAPS;
    next->secure_exec = setid || (next->uid != root &&
        (effective || (next->cap_permitted & ~next->cap_ambient)));
    /* Linux fs/exec.c:setup_new_exec clears pdeath_signal on bprm->secureexec
     * so a parent cannot signal a privileged program. */
    if (next->secure_exec) next->pdeath_signal = 0;
    /* setup_new_exec resets dumpability, then commit_creds may lower it. */
    if (old->uid != old->euid || old->gid != old->egid ||
        old->euid != next->euid || old->egid != next->egid ||
        old->fsuid != next->fsuid || old->fsgid != next->fsgid ||
        (next->cap_permitted & ~old->cap_permitted))
        sched_task_mm(next)->nondumpable = true;
    return 0;
}

/** @brief Map a pre-bound image and prepare the new MM's native entry stack.
 * @param task Prepared/unstarted task retaining its actual executable path.
 * @param old Exec syscall owner and previous credentials, or NULL for launch.
 * @param execfn Original AT_EXECFN string, or NULL for the diagnostic default.
 * @return Zero or negative load/metadata/entropy/stack errno. Caller owns the
 * execution transaction and loader serialization; pathname diagnostics never
 * reopen the image. Pending kernel launches use the ordinary shebang handler
 * after final credentials are set. Failed staging keeps all arguments, paths
 * and MM references cleanup-owned before any started-task publication. Mapping
 * EAGAIN in an armed exec retry scope is logged at DEBUG; terminal failures
 * include their returned errno at ERROR.
 */
static int userland_load_task_image_locked(struct task_struct *task, struct task_struct *old, const char *execfn)
{
    struct elf_image_info loaded;

    if (!task) {
        return -22;
    }
    if ((task->flags & TASK_FLAG_STARTED) && task->frame.rip != 0) {
        return 0;
    }
    /* A started task must have a complete saved frame. Rebuilding a zero RIP
     * from the ELF entry would hide a scheduler ownership bug and lose the
     * rest of the register state, so fail it instead of changing semantics. */
    if ((task->flags & TASK_FLAG_STARTED) && task->entry != 0 && task->frame.rip == 0) {
        console_error("[reliefnt] refusing started task with zero RIP pid=%u entry=0x%llx\n",
                       task->pid, (unsigned long long)task->entry);
        return -8;
    }
    int entropy_result = kernel_random_fill(task->dynamic_launch.random, sizeof(task->dynamic_launch.random));
    if (entropy_result < 0) {
        console_error("[reliefnt] image entropy failed path=%s ret=%d\n", task->path, entropy_result);
        return entropy_result;
    }
    if (task->flags & TASK_FLAG_PENDING_LOAD) {
        int script_ret=userland_resolve_pending_scripts(task,execfn ? execfn : task->path);
        if(script_ret)return script_ret;
        const struct path *image=&sched_task_mm(task)->executable_path;
        const struct storage_node *node=vfs_path_node(image);
        if(!node || node->type!=RELIEFOS_FS_TYPE_FILE)return -13;
        task->image_node=*node;
        int ret=fs_permissions_check_path(task,image,FS_ACCESS_EXEC,false);
        if(!ret)ret=storage_inode_refresh(&task->image_node);
        if(!ret)ret=storage_inode_get(&task->image_node,&sched_task_mm(task)->executable_inode);
        if(!ret) {
            ret=storage_inode_deny_write(sched_task_mm(task)->executable_inode);
            if(!ret)sched_task_mm(task)->executable_denied_write=true;
        }
        if (ret < 0) return ret;
        ret = elf64_map_task_image(task, old ? old : task, image, &loaded);
        if (ret < 0) {
            console_log(old && old->lookup_scope.armed && ret == -EAGAIN ?
                        CONSOLE_LOG_DEBUG : CONSOLE_LOG_ERROR,
                        "[reliefnt] executable mapping path=%s result=%d\n", task->path, ret);
            return ret;
        }
        sched_task_mm(task)->program_break_base = loaded.program_break;
        if (!sched_task_mm(task)->program_break_base) {
            sched_task_mm(task)->program_break_base = (loaded.high_vaddr + loaded.load_bias + 4095ULL) & ~4095ULL;
        }
        sched_task_mm(task)->program_break = sched_task_mm(task)->program_break_base;
        sched_task_mm(task)->program_data_size = loaded.program_data_size;
        task->flags &= ~TASK_FLAG_PENDING_LOAD;
    } else if (task->image && task->image_len) {
        if (!elf64_load_address_space(sched_task_as(task), task->image, task->image_len, &loaded)) {
            console_error("[reliefnt] failed to load %s into private address space\n", task->name);
            return -8;
        }
        free_image_buffer(task->image, task->image_len);
        task->image = NULL;
        task->image_len = 0;
    } else {
        console_error("[reliefnt] image has no pending load path=%s flags=0x%x node=%u\n",
                       task->path, task->flags, task->image_node.type);
        return -8;
    }

    task->entry = loaded.interpreter_entry;
    task->exec_phnum = loaded.phnum;
    task->dynamic_launch.main_entry = loaded.entry;
    task->dynamic_launch.main_phdr = loaded.phdr_vaddr;
    task->dynamic_launch.main_base = loaded.load_bias;
    task->frame.rip = task->entry;
    task->frame.rsp = task->stack_top;
    task->frame.rflags = 0x202;
    task->frame.cs = RELIEFNT_USER_CS;
    task->frame.ss = RELIEFNT_USER_DS;
    if (old) {
        int ret = userland_prepare_exec_credentials(task, old);
        if (ret < 0) return ret;
    }
    uint64_t vdso_ehdr;
    int ret = vdso_map_task(task, &vdso_ehdr);
    if (ret < 0) return ret;
    ret = prepare_user_exec_stack(task, execfn, vdso_ehdr);
    if (ret < 0) {
        console_error("[reliefnt] failed to prepare argv/envp for %s\n", task->name);
        return ret;
    }
    task->flags |= TASK_FLAG_STARTED;

    return 0;
}

static bool userland_load_task_image(struct task_struct *task)
{
    bool result;
    uint64_t execution_flags;
    uint64_t loader_flags;
    /* An already-started task with a live user RIP needs no image work; skip
     * the execution/loader lock round-trip entirely (matches the early-out in
     * userland_load_task_image_locked). This is the per-return hot path. */
    if (task && (task->flags & TASK_FLAG_STARTED) && task->frame.rip != 0)
        return true;
    /* Keep the lock order consistent with page-fault lazy mapping:
     * execution transaction -> ELF scratch lock -> storage.  Taking the ELF
     * lock first here used to deadlock with a CPU handling a file-backed page
     * fault: the scheduler-side loader then waited for storage's execution
     * lock while the fault path already owned that lock and waited for the
     * ELF scratch buffer.  The execution lock is reentrant, so storage calls
     * below safely join this transaction. */
    kernel_execution_lock_irqsave(&execution_flags);
    userland_loader_lock(&loader_flags);
    int load_result = userland_load_task_image_locked(task, NULL, NULL);
    result = load_result == 0;
    if (!result)
        console_error("[reliefnt] image load failed pid=%u path=%s flags=0x%x ret=%d\n",
                       task->pid, task->path, task->flags, load_result);
    userland_loader_unlock(loader_flags);
    kernel_execution_unlock_irqrestore(execution_flags);
    return result;
}

/** @brief Check directory search permissions on each actual launch component.
 * @param context Borrowed target task with final filesystem credentials.
 * @param directory Held directory retaining its filesystem provider.
 * @return Zero or negative DAC errno, without name replay or graph locks.
 * Caller owns execution and the resolver keeps the directory alive over I/O.
 */
static int userland_image_search(void *context,const struct path *directory)
{return fs_permissions_check_path(context,directory,FS_ACCESS_EXEC,false);}

/** @brief Bind an unpublished task to its actual authorized executable inode.
 * @param task New task with owned graph/root/cwd under execution ownership.
 * @param path Borrowed kernel pathname, needed only through this resolution.
 * @return Zero or lookup/type/DAC errno with the old binding intact on error.
 * Rebinding is only for an unstarted task before its MM acquired an inode.
 * Successful publication transfers one path; no scheduler/graph/module lock
 * spans filesystem callbacks, and diagnostics are never used on later load.
 */
static int userland_bind_pending_image(struct task_struct *task,const char *path)
{
    if(!task || !path || sched_task_mm(task)->executable_inode)return -22;
    struct vfs_lookup_result found={0};const struct task_fs_paths *paths=sched_task_paths(task);
    struct vfs_lookup_policy policy={.flags=VFS_LOOKUP_FOLLOW,.search=userland_image_search,.context=task};
    int rc=vfs_path_resolve(paths->ns,&paths->root,&paths->cwd,path,&policy,&found);
    if(!rc && vfs_path_node(&found.path)->type!=RELIEFOS_FS_TYPE_FILE)rc=-13;
    if(!rc)rc=fs_permissions_check_path(task,&found.path,FS_ACCESS_EXEC,false);
    if(!rc) {
        struct path previous=sched_task_mm(task)->executable_path;
        sched_task_mm(task)->executable_path=found.path;found.path=(struct path){0};
        sched_set_task_image_node(task->pid,vfs_path_node(&sched_task_mm(task)->executable_path));
        vfs_path_put(&previous);
    }
    vfs_path_put(&found.path);return rc;
}

/** @brief Open the initial console once and share the open file across descriptors 0-2. */
static int console_on_rootfs(struct task_struct *task)
{
    const struct task_fs_paths *paths = sched_task_paths(task);
    struct path path = {0};
    int rc = vfs_path_lookup(paths->ns, &paths->root, &paths->root, "/dev/console",
                             VFS_LOOKUP_FOLLOW, &path);
    if (rc) return rc;
    int fd = task_open_device_path(task, &path, O_RDWR | O_NOCTTY, "/dev/console");
    vfs_path_put(&path);
    if (fd < 0) return fd;
    struct task_file *file = task_file_for_fd(task, fd);
    for (int i = 1; i <= 2; ++i) {
        rc = task_install_fd_reference(task, i, file, 0);
        if (rc < 0) return rc;
    }
    return 0;
}

/**
 * @brief Create the user task for path, attach image/exec/fd parameters, and return its PID or a negative errno.
 * @param path Borrowed resolved executable diagnostic name.
 * @param task_name Borrowed process name, copied by task creation.
 * @param launch Optional borrowed argv/env/data copied before publication.
 * @param parent Parent PID; initialized filesystem paths are inherited.
 * @param flags Native task flags supplied by the authorized launcher.
 * @param stdin_fd Parent input descriptor, or negative to keep default setup.
 * @param stdout_fd Parent output descriptor, or negative for default setup.
 * @param stderr_fd Parent error descriptor, or negative for default setup.
 * @param make_ready Nonzero to publish after all references/parameters attach.
 * @return PID or negative errno. Uses inherited filesystem state or initializes
 * a fresh graph/root/cwd from the published boot namespace before binding the
 * image. Runnable publication checks the current cgroup PID quota.
 * Execution-owned task context; no scheduler lock spans backend I/O.
 */
static int64_t spawn_pending_image_ex(const char *path, const char *task_name,
                                      const struct exec_launch *launch,
                                      uint32_t parent, uint32_t flags,
                                      int stdin_fd, int stdout_fd, int stderr_fd,
                                      int make_ready)
{
    int64_t prepared = sched_create_user_task(task_name, 0, USER_STACK_TOP, parent, flags);
    if (prepared < 0) return prepared;
    uint32_t pid = (uint32_t)prepared;
    int fs_ret=sched_task_fs_start(sched_find(pid),vfs_system_namespace());
    if(fs_ret<0){sched_exit(pid,127);return fs_ret;}
    sched_set_task_path(pid, path);
    fs_ret=userland_bind_pending_image(sched_find(pid),path);
    if(fs_ret<0){sched_exit(pid,127);return fs_ret;}
    if (launch) {
        int ret = sched_set_task_exec_params(pid, launch->argc, (char *const *)launch->argv,
                                            launch->envc, (char *const *)launch->envp,
                                            launch->data, launch->data_len);
        if (ret < 0) { sched_exit(pid, 127); return ret; }
    }
    if (!parent) {
        int rc = console_on_rootfs(sched_find(pid));
        if (rc) console_warn("[boot] unable to open /dev/console (%d)\n", rc);
    } else if (stdin_fd < 0 && stdout_fd < 0 && stderr_fd < 0) {
        struct task_struct *source = sched_find(parent);
        for (int fd = 0; fd < 3; ++fd) {
            struct task_file *file = task_file_for_fd(source, fd);
            if (!file) continue;
            int rc = task_install_fd_reference(sched_find(pid), fd, file, 0);
            if (rc < 0) { sched_exit(pid, 127); return rc; }
        }
    }
    if (stdin_fd >= 0 || stdout_fd >= 0 || stderr_fd >= 0) {
        struct task_struct *child = sched_find(pid);
        struct task_struct *parent_task = sched_find(parent);
        if (!child || syscall_inherit_task_fds(parent_task, child,
                                               stdin_fd, stdout_fd, stderr_fd) < 0) {
            sched_exit(pid, 127);
            return -9;
        }
    }
    /* Make the task runnable only after every field used by the loader and
     * scheduler has been published.  Bootstrap callers may defer this one
     * final transition while they attach the controlling PTY. */
    if (make_ready) {
        int rc = sched_publish_user_task(pid);
        if (rc) { sched_exit(pid, 127); return rc; }
    }
    return pid;
}

/** @brief Create a pre-bound pending image for an internal kernel launcher.
 * @param path Borrowed kernel pathname, resolved before task publication.
 * @param task_name Borrowed diagnostic command name, copied into the child.
 * @param launch Optional copied launch vectors/data.
 * @param parent Parent PID for filesystem/credential inheritance.
 * @param flags Authorized internal task flags.
 * @param stdin_fd Parent stdin descriptor or negative for defaults.
 * @param stdout_fd Parent stdout descriptor or negative for defaults.
 * @param stderr_fd Parent stderr descriptor or negative for defaults.
 * @param make_ready Whether to publish after all references are installed.
 * @return PID or negative errno with child resources retired on failure.
 * Execution ownership required; one resolver handles services and ordinary
 * launches, without a private text route or scheduler lock across callbacks.
 */
static int64_t spawn_path_internal_ex(const char *path,const char *task_name,
                                      const struct exec_launch *launch,uint32_t parent,
                                      uint32_t flags,int stdin_fd,
                                      int stdout_fd,int stderr_fd,int make_ready)
{
    return spawn_pending_image_ex(path,task_name,launch,parent,flags,
        stdin_fd,stdout_fd,stderr_fd,make_ready);
}

static int64_t spawn_path_internal(const char *path, const char *task_name,
                                   const struct exec_launch *launch,
                                   uint32_t parent, uint32_t flags,
                                   int stdin_fd, int stdout_fd, int stderr_fd)
{
    return spawn_path_internal_ex(path, task_name, launch, parent, flags,
                                  stdin_fd, stdout_fd, stderr_fd, 1);
}

static int64_t spawn_path_internal_deferred(const char *path, const char *task_name,
                                            const struct exec_launch *launch,
                                            uint32_t parent, uint32_t flags,
                                            int stdin_fd, int stdout_fd, int stderr_fd)
{
    return spawn_path_internal_ex(path, task_name, launch, parent, flags,
                                  stdin_fd, stdout_fd, stderr_fd, 0);
}

/**
 * @brief Wait for runnable work, dropping the execution transaction while idle.
 * @param execution_flags IRQ state of the single held execution transaction;
 * updated when it is reacquired after idle. Caller must not hold other locks.
 * @return A task reserved by the current CPU, with the transaction held.
 */
static struct task_struct *wait_for_runnable_task(uint64_t *execution_flags)
{
    struct task_struct *next;
    for (;;) {
        sched_cleanup_poll(8);
        if ((next = sched_select_next_user())) break;
        /* Selection retired the previous CR3 and task reservation. Run the
         * timer-paced DRM service away from the active trap-return stack. */
        uint32_t cpu = smp_current_cpu();
        if (cpu >= SMP_MAX_CPUS) cpu = 0;
        struct sched_idle_service_state state = {
            .execution_flags = *execution_flags,
        };
        void *stack_top = &sched_idle_service_stacks[cpu]
            [SCHED_IDLE_SERVICE_STACK_BYTES];
        arch_call_on_stack(stack_top, sched_idle_service_wait, &state);
        *execution_flags = state.execution_flags;
    }
    return next;
}

/**
 * @brief Serialize task retirement and selection against exec, exit and reaping.
 * @param frame Current user frame, or NULL on AP entry or a selection retry.
 * @param timer True only for an acknowledged user timer-return entry.
 * Caller has interrupts disabled and must not hold the execution transaction.
 * Saves a live frame's FPU and GS before releasing its CPU reservation; retries
 * without a live frame only consume saved state, never overwrite it.
 * @return A CPU-reserved task ready for user entry, or NULL for an invalid frame.
 */
static struct task_struct *userland_schedule_entry(struct trap_frame *frame, bool timer)
{
    uint64_t execution_flags;
    sched_account_schedule();
    kernel_execution_lock_scoped_irqsave(&execution_flags,
        lock_profile_schedule_scope(frame ? frame->vector : UINT64_MAX, timer));
    if (timer) sched_run_pressure_maintenance(frame);
    /* Pure-CPU user tasks reach this scheduler boundary from timer return. */
    sched_run_deferred_maintenance();
    struct task_struct *current;
    struct task_struct *next;
    int live_fpu_saved;
retry:
    live_fpu_saved = 0;
    current = sched_current_task();
    if (current && current->kind == TASK_KIND_USER && frame &&
        current->state != TASK_EXITED) {
        /* A faulting user RIP may be zero. Deliver its synchronous signal
         * before validating the frame that will actually return to userspace. */
        if ((frame->cs & 3ULL) == 3ULL) {
            /* Install a pending user signal handler on this live return
             * frame before it is published to the scheduler.  The FPU image
             * is only read when a handler frame is actually built; signal
             * queueing is serialized under the execution lock, so the
             * pending check cannot race the delivery. */
            if (sched_task_pending(current) & ~current->blocked_signals) {
                arch_fpu_save(sched_task_fpu_state(current));
                live_fpu_saved = 1;
                if (kernel_signal_deliver_pending_outer(current, frame) == SWAP_STORAGE_CONTENDED)
                    sched_sleep_current_until(time_ticks() + 1);
            }
            /* Keep a syscall's RUNNING state and fair-accounting interval
             * intact when the same task can safely return immediately. A
             * rejected attempt falls through to full capture and selection. */
            if (!live_fpu_saved &&
#ifdef CONFIG_SWAP
                !sched_exec_staged(current) &&
#endif
#ifdef CONFIG_SECCOMP_FILTER
                !current->restart_syscall &&
#endif
                sched_try_resume_current_user_frame(frame)) {
                arch_set_user_fs(current->fs_base);
                if (current->gs_restore_pending)
                    arch_restore_user_gs(current);
                kernel_execution_unlock_irqrestore(execution_flags);
                return current;
            }
            /* Selection can publish this task to another CPU, and idle can
             * release execution ownership entirely. Snapshot while this live
             * frame still owns the hardware image. A selection retry has no
             * live frame and must preserve the selected task's saved image. */
            if (!live_fpu_saved && current->state != TASK_EXITED)
                arch_fpu_save(sched_task_fpu_state(current));
            if (current->state != TASK_EXITED)
                arch_capture_user_gs(current);
            if (current->state != TASK_EXITED && !sched_capture_current_user_frame(frame)) {
                console_error("[reliefnt] rejected scheduler frame pid=%u rip=0x%llx cs=0x%llx\n",
                               current->pid,
                               (unsigned long long)frame->rip,
                               (unsigned long long)frame->cs);
                kernel_execution_unlock_irqrestore(execution_flags);
                return NULL;
            }
        } else {
            console_warn("[reliefnt] ignored invalid scheduler frame pid=%u rip=0x%llx cs=0x%llx\n",
                           current->pid,
                           (unsigned long long)frame->rip,
                           (unsigned long long)frame->cs);
            kernel_execution_unlock_irqrestore(execution_flags);
            return NULL;
        }
    }
    if (current && current->kind == TASK_KIND_USER && current->state == TASK_EXITED) {
        if (!live_fpu_saved && current->core_dump && coredump_capture)
            coredump_capture(current, frame);
        /* Stop using the retiring page tables before releasing the last mm
         * reference. Other threads retain their own reference to shared mm. */
        paging_load_cr3(paging_kernel_cr3());
        sched_quiesce_exited_current();
        sched_release_task_resources(current);
    }

    sched_cleanup_poll(8);

    next = sched_select_next_user();
    if (!next && current && current->kind == TASK_KIND_USER && current->state == TASK_READY) {
        next = sched_reclaim_current_user();
    }
    if (!next) {
        next = wait_for_runnable_task(&execution_flags);
    }
    if (!next) {
        kernel_execution_unlock_irqrestore(execution_flags);
        return NULL;
    }
    int rseq_result = sched_rseq_notify(next, &next->frame, smp_current_cpu(),
                                        next->frame.vector != 0x80);
    if (rseq_result == SWAP_STORAGE_CONTENDED) {
        sched_sleep_current_until(time_ticks() + 1);
        (void)sched_capture_current_user_frame(&next->frame);
        frame = NULL;
        goto retry;
    }
    if (rseq_result < 0)
        kernel_signal_force_fault(next, 11, LINUX_SI_KERNEL, next->rseq_area);
    if (kernel_signal_deliver_pending_outer(next, &next->frame) == SWAP_STORAGE_CONTENDED)
        sched_sleep_current_until(time_ticks() + 1);
    if (next->state == TASK_EXITED) { frame = NULL; goto retry; }
    if (next->state == TASK_STOPPED || next->state == TASK_BLOCKED) {
        (void)sched_capture_current_user_frame(&next->frame);
        frame = NULL;
        goto retry;
    }
#ifdef CONFIG_SWAP
    if (sched_exec_staged(next)) {
        /* The old MM is past exec's irreversible point. Continue entirely
         * at this real scheduler boundary; never execute its old RIP again. */
        storage_set_io_async_context(false);
        int result = userland_exec_continue(next);
        if (result == KERNEL_SYSCALL_EXEC_COMMIT_WAIT) {
            sched_sleep_current_until(time_ticks() + 1);
            (void)sched_capture_current_user_frame(&next->frame);
            frame = NULL;
            goto retry;
        }
        if (result == KERNEL_SYSCALL_EXEC_FATAL || next->state == TASK_EXITED) {
            frame = NULL;
            goto retry;
        }
        if (result) {
            userland_exec_cancel(next);
            sched_exit(next->pid, 127);
            frame = NULL;
            goto retry;
        }
        task_release_syscall_file(next);
    }
#endif
#ifdef CONFIG_SECCOMP_FILTER
    if (next->restart_syscall) {
        if (cgroup2_memory_high_pending && cgroup2_memory_high_pending(next) &&
            cgroup2_memory_high_handle && cgroup2_memory_high_handle(next, &next->frame)) {
            (void)sched_capture_current_user_frame(&next->frame);
            frame = NULL;
            goto retry;
        }
        /* Complete an admitted syscall from this kernel-owned frame. No
         * user instruction can run between the park and the continuation. */
        paging_load_cr3_if_changed(sched_task_cr3(next));
        arch_fpu_restore(sched_task_fpu_state(next));
        arch_restore_user_gs(next);
        bool complete = syscall_resume_parked(next);
        if (complete && next->state == TASK_RUNNING &&
            kernel_signal_deliver_pending_outer(next, &next->frame) == SWAP_STORAGE_CONTENDED)
            sched_sleep_current_until(time_ticks() + 1);
        if (!complete || next->state != TASK_RUNNING) {
            if (next->state != TASK_EXITED)
                (void)sched_capture_current_user_frame(&next->frame);
            frame = NULL;
            goto retry;
        }
    }
#endif
    if (!userland_load_task_image(next)) {
        sched_exit(next->pid, 127);
        frame = NULL;
        goto retry;
    }
    if (cgroup2_memory_high_handle && cgroup2_memory_high_handle(next, &next->frame)) {
        (void)sched_capture_current_user_frame(&next->frame);
        frame = NULL;
        goto retry;
    }
    arch_set_user_fs(next->fs_base);
    arch_restore_user_gs(next);
    /* Even the original task may have run elsewhere while this CPU idled.
     * Only its saved image is authoritative after ownership was released. */
    arch_fpu_restore(sched_task_fpu_state(next));
    if (!sched_account_user_return()) {
        (void)sched_capture_current_user_frame(&next->frame);
        frame = NULL;
        goto retry;
    }
    kernel_execution_unlock_irqrestore(execution_flags);
    return next;
}

/** @brief Schedule from an ordinary saved user frame without timer maintenance.
 * @param frame Borrowed user frame, nullable for a selection retry.
 * @return CPU-reserved next task, or NULL for invalid input. IRQs are disabled;
 * the caller must not hold the execution writer or transfer frame ownership.
 */
struct task_struct *userland_schedule_from_frame(struct trap_frame *frame)
{ return userland_schedule_entry(frame, false); }

/** @brief Schedule after the acknowledged PIT/AP user timer return.
 * @param frame Borrowed interrupted user frame, nullable. @return CPU-reserved
 * next task or NULL. IRQs are disabled; bounded pressure maintenance returns
 * on its service stack before scheduling and no frame ownership transfers.
 */
struct task_struct *userland_schedule_from_timer(struct trap_frame *frame)
{ return userland_schedule_entry(frame, true); }

static void userland_enter_task(struct task_struct *task) __attribute__((noreturn));

/**
 * @brief Log and enter the task's user frame at its CR3; falls into the idle loop if none.
 */
static void userland_enter_task(struct task_struct *task)
{
    if (!task) {
        console_fatal("[reliefnt] no runnable Ring-3 task, entering idle\n");
        kernel_idle_loop();
    }
    console_info("[reliefnt] scheduler entering pid=%u name=%s rip=0x%llx rsp=0x%llx cr3=0x%llx\n",
                   task->pid,
                   task->name,
                   (unsigned long long)task->frame.rip,
                   (unsigned long long)task->frame.rsp,
                   (unsigned long long)(*sched_task_as(task)).cr3);
    smp_mark_bsp_user_entry();
    arch_enter_user_frame(&task->frame, (*sched_task_as(task)).cr3);
}

/**
 * @brief Return the boot loader kernel command line captured at init time.
 * @return NUL-terminated raw command line for /proc/cmdline; never NULL, an
 * empty string when the Multiboot2 info carried none. The string lives in
 * GRUB-provided memory that stays mapped for the kernel lifetime.
 */
const char *userland_boot_cmdline(void)
{
    return boot_cmdline ? boot_cmdline : "";
}

/**
 * @brief Prepare runtime objects in the assembled namespace and start PID1.
 * @param boot Borrowed boot handoff; namespace already owns root/providers.
 * @return None. Stops at idle on missing root/namespace or failed launch;
 * otherwise starts the configured user image with inherited actual root/cwd.
 * Exclusive boot execution precedes user tasks and secondary CPU startup.
 */
void userland_init(const struct boot_info *boot)
{
    int64_t pid;

    console_info("[reliefnt] userland storage load started modules=%u\n",
                   boot ? boot->module_count : 0);
    boot_cmdline = boot ? boot->cmdline : 0;

    if (!storage_ready()) {
        console_fatal("[reliefnt] no initial root filesystem available for userland\n");
        kernel_idle_loop();
    }

    struct mnt_namespace *namespace=vfs_system_namespace();
    if(!namespace) {
        console_fatal("[reliefnt] initial mount namespace is unavailable\n");
        kernel_idle_loop();
    }
    const char *env[] = {"PATH=/sbin:/usr/sbin:/bin:/usr/bin", "HOME=/root", "PWD=/",
                        "TERM=xterm-256color", NULL};
    char init_path[256];
    int init_ret=init_program_path(boot ? boot->cmdline : NULL,storage_initramfs_active(),init_path,sizeof(init_path));
    if(init_ret) {
        console_fatal("[boot] invalid %s override ret=%d\n",storage_initramfs_active() ? "rdinit=" : "init=",init_ret);
        kernel_idle_loop();
    }
    const char *argv[] = {init_path, NULL};
    struct exec_launch launch = {0};
    if (build_exec_launch(&launch, init_path, argv, env) < 0) {
        console_fatal("[reliefnt] cannot prepare PID 1 arguments\n");
        kernel_idle_loop();
    }
    pid = spawn_path_internal_deferred(init_path, "init", &launch, 0, 0, -1, -1, -1);
    if (pid != 1) {
        console_fatal("[reliefnt] cannot execute PID 1 path=%s ret=%lld; boot stopped\n",
                       init_path, (long long)pid);
        kernel_idle_loop();
    }
    init_pid = (uint32_t)pid;
    console_info("[reliefnt] PID 1 path=%s console=tty1\n", init_path);
    int publish = sched_publish_user_task(init_pid);
    if (publish < 0) {
        console_fatal("[boot] cannot publish PID 1 ret=%d\n", publish);
        kernel_idle_loop();
    }
}

/**
 * @brief Enter the first runnable user task; falls to the idle loop if userland failed to load.
 */
void userland_enter_first(void)
{
    struct task_struct *first;
    if (!init_pid) {
        console_fatal("[reliefnt] no Ring-3 userland loaded\n");
        kernel_idle_loop();
    }
    /* Load and reserve the first task on the BSP before releasing APs. This
     * avoids concurrent lazy ELF mapping and gives every AP a stable initial
     * task table/address space to observe. */
    /* PID 1 must already belong to init before workers allocate their PIDs. */
    kernel_deferred_start();
    first = userland_schedule_from_frame(NULL);
    userland_enter_task(first);
}

/**
 * @brief Terminate the current user task and let the scheduler own the single exit log event.
 * @param code Process exit status passed to the scheduler.
 */
void userland_process_exit(uint64_t code)
{
    sched_exit(sched_current_pid(), code);
}

/** @brief Release one unpublished prepared image and all of its owned state.
 * @param prepared Detached prepared task, nullable; no graph/loader lock held.
 */
static void userland_discard_prepared(struct task_struct *prepared)
{
    if (!prepared) return;
    kernel_free(prepared->exec_argv); kernel_free(prepared->exec_envp); kernel_free(prepared->exec_data);
    address_space_destroy(sched_task_as(prepared));
    sched_task_vma_release(prepared);
    sched_task_fs_release(prepared);kernel_free(prepared);
}

/** @brief Publish a completely loaded image after all old-MM cleanup finishes.
 * @param task Current task. @param prepared Detached owned image.
 * @return Zero; all resources move exactly once or retire after publication.
 * The user namespace reference remains owned by the live task across the credential copy.
 */
static int userland_commit_prepared(struct task_struct *task, struct task_struct *prepared)
{
    sched_exec_replace_mm(task, sched_task_as(prepared));
    task->address_space = prepared->address_space;
    /* no_new_privs and seccomp belong to the surviving thread, not its image. */
    task->credentials = prepared->credentials;
    task->entry = prepared->entry;
    task->stack_top = prepared->stack_top;
    task->stack_low = prepared->stack_low;
    sched_task_mm(task)->program_break_base = sched_task_mm(prepared)->program_break_base;
    sched_task_mm(task)->program_break = sched_task_mm(prepared)->program_break;
    kernel_free(task->exec_argv); kernel_free(task->exec_envp); kernel_free(task->exec_data);
    task->loader_state = prepared->loader_state;
    prepared->exec_argv=prepared->exec_envp=NULL;prepared->exec_data=NULL;
    kernel_signal_reset_handlers(task);
    task->frame = prepared->frame;
    (void)ptrace_exec_event(task);
    uint32_t preserved = task->flags & (TASK_FLAG_ELEVATED_ADMIN | TASK_FLAG_WAITABLE_CHILD);
    task->flags = preserved | TASK_FLAG_STARTED;
    copy_text(task->name_storage, sizeof(task->name_storage), prepared->name_storage);
    task->name = task->name_storage;
#ifdef CONFIG_SWAP
    *sched_futex_exit_cursor(task) = (struct futex_exit_cursor){0};
#endif
    do_close_on_exec(task->files);
    arch_fpu_task_init(sched_task_fpu_state(task));
    arch_fpu_restore(sched_task_fpu_state(task));
    console_debug("[reliefnt] exec pid=%u path=%s committed cr3=0x%llx\n",
                   task->pid, prepared->path,
                   (unsigned long long)(*sched_task_as(task)).cr3);
    sched_task_fs_release(prepared);kernel_free(prepared);
    return 0;
}

/** @brief Detach and release an uninstalled committed exec image once.
 * @param task Execution-owned task; a missing continuation is a no-op.
 */
void userland_exec_cancel(struct task_struct *task)
{
#ifdef CONFIG_SWAP
    userland_discard_prepared(sched_exec_take(task));
#else
    (void)task;
#endif
}

/** @brief Advance a committed exec only from the scheduler-owned gate.
 * @param task Execution-owned task holding the prepared image.
 * @return Zero on installation, private wait while siblings clean up, or a
 * private fatal result after unrecoverable failure terminates the old image.
 */
int userland_exec_continue(struct task_struct *task)
{
#ifdef CONFIG_SWAP
    struct task_struct *prepared = sched_exec_staged(task);
    if (!prepared) return -EINVAL;
    int ret = sched_prepare_exec_current(task);
    if (ret == -EAGAIN) return KERNEL_SYSCALL_EXEC_COMMIT_WAIT;
    if (ret < 0) {
        userland_exec_cancel(task);
        sched_exit(task->pid, 127);
        return KERNEL_SYSCALL_EXEC_FATAL;
    }
    prepared = sched_exec_take(task);
    return userland_commit_prepared(task, prepared);
#else
    (void)task; return -ENOSYS;
#endif
}

/**
 * @brief Prepare a replacement image and stack before committing exec.
 * @param image Actual held executable path retaining its filesystem provider.
 * @param execfn Original exec filename for AT_EXECFN, including fd-relative names.
 * @param argc Number of entries in argv.
 * @param argv Kernel-owned argv pointers into data.
 * @param envc Number of entries in envp.
 * @param envp Kernel-owned envp pointers into data.
 * @param data Packed argument/environment storage copied from user memory.
 * @param data_len Number of valid data bytes.
 * @return Zero after committing the new image, or a negative errno with the
 * old image intact. The prepared task owns an independent filesystem state;
 * interpreter lookup uses the caller's graph and active retry scope.
 */
int userland_exec_current_path(const struct path *image,const char *execfn,
                               uint32_t argc, char *const argv[],
                               uint32_t envc, char *const envp[],
                               const char *data, uint32_t data_len)
{
    struct task_struct *task = sched_current_task();
    struct storage_node node;
    struct task_struct *prepared = NULL;
    char task_name[SCHED_TASK_NAME_LEN];
    int ret;
    const struct storage_node *held=vfs_path_node(image);
    if (!task || task->kind != TASK_KIND_USER || !held || !execfn) {
        return -22;
    }
    if (task->nproc_exceeded) {
        if (sched_user_task_count(task->uid) > sched_task_limits(task)->nproc.rlim_cur) return -11;
        task->nproc_exceeded = false;
    }
    node=*held;ret=storage_inode_refresh(&node);
    if (ret < 0 || node.type != RELIEFOS_FS_TYPE_FILE) {
        return ret < 0 ? ret : -13;
    }
    ret = fs_permissions_check_path(task,image,FS_ACCESS_EXEC,false);
    if (ret < 0) return ret;
    if (argc > SCHED_EXEC_ARG_MAX || envc > SCHED_EXEC_ENV_MAX || data_len > SCHED_EXEC_DATA_MAX)
        return -7;
    const char *leaf=vfs_path_name(image);
    task_name_from_path(leaf && leaf[0] ? leaf : execfn,task_name,sizeof(task_name));
    char display[RELIEFOS_FS_PATH_LEN];
    if(vfs_path_format_link(task_lookup_namespace(task),&sched_task_paths(task)->root,image,display,sizeof(display)))
        copy_text(display,sizeof(display),execfn);
    prepared = kernel_malloc(sizeof(*prepared));
    if (!prepared) return -12;
    __builtin_memset(prepared, 0, sizeof(*prepared));
    /* The live task keeps ownership of the namespace until commit or discard. */
    prepared->credentials = task->credentials;
    sched_task_fs_inherit(prepared,task);
    vfs_path_get(image,&prepared->address_space.executable_path);
    copy_text(prepared->cwd, sizeof(prepared->cwd), sched_task_cwd(task));
    copy_text(prepared->root_dir, sizeof(prepared->root_dir), sched_task_root(task));
    prepared->limits = *sched_task_limits(task);
    prepared->stack_top = USER_STACK_TOP;
    prepared->stack_low = USER_STACK_TOP - (uint64_t)RELIEFNT_USER_STACK_PAGES * 4096ULL;
    prepared->address_space.initial_stack_top = prepared->stack_top;
    prepared->address_space.initial_stack_low = prepared->stack_low;
    prepared->image_node = node;
    copy_text(prepared->name_storage,sizeof(prepared->name_storage),task_name);
    prepared->name = prepared->name_storage;
    prepared->flags = TASK_FLAG_PENDING_LOAD;
    prepared->address_space.nondumpable = fs_permissions_check_path(task,image,FS_ACCESS_READ,false)<0;
    copy_text(prepared->path,sizeof(prepared->path),display);
    ret = sched_copy_task_exec_params(prepared, argc, argv, envc, envp, data, data_len);
    if (ret < 0) goto failed;
    ret = -12;
    if (!task_name[0] || !address_space_create(sched_task_as(prepared)) ||
        !address_space_map_user_stack(sched_task_as(prepared), USER_STACK_TOP)) goto failed;
    uint64_t generation;
    if (mm_context_ensure_generation(sched_task_as(prepared), &generation) < 0) goto failed;

    uint64_t loader_flags;
    userland_loader_lock(&loader_flags);
    ret = userland_load_task_image_locked(prepared, task, execfn);
    userland_loader_unlock(loader_flags);
    if (ret < 0) goto failed;

#ifdef CONFIG_SWAP
    /* The successful loader returned with no accepted command pending. */
    storage_release_task_io(task->pid);
    /* The normalized debug entry has no saved user frame to resume. */
    if (!sched_exec_stage(task, prepared)) { ret=-EBUSY; goto failed; }
    storage_set_io_async_context(false);
    return userland_exec_continue(task);
#else
    ret = sched_prepare_exec_current(task);
    if (ret < 0) goto failed;
    return userland_commit_prepared(task, prepared);
#endif
failed:
    userland_discard_prepared(prepared);
    return ret;
}

/**
 * @brief Build the exec vector and spawn path as a child of the current task; returns the child PID or a negative errno.
 */
int64_t userland_spawn_path_argv(const char *path,
                                 const char *const argv[],
                                 const char *const envp[])
{
    char task_name[SCHED_TASK_NAME_LEN];
    struct exec_launch launch;
    uint32_t parent = sched_current_pid();
    int64_t pid;
    int ret;

    if (!path || !path[0]) {
        return -22;
    }
    task_name_from_path(path, task_name, sizeof(task_name));
    if (!task_name[0]) {
        return -22;
    }

    ret = build_exec_launch(&launch, path, argv, envp);
    if (ret < 0) {
        return ret;
    }

    pid = spawn_path_internal(path, task_name, &launch, parent, 0, -1, -1, -1);
    if (pid > 0) {
        console_debug("[reliefnt] spawn path=%s pid=%u parent=%u\n",
                       path,
                       (unsigned)pid,
                       parent);
    }
    return pid;
}

/**
 * @brief Spawns a user executable with explicitly inherited standard streams.
 * @param path NUL-terminated executable path in ReliefOS Unix syntax.
 * @param argv Optional NUL-terminated argument vector copied into the child.
 * @param envp Optional NUL-terminated environment vector copied into the child.
 * @param stdin_fd Caller file descriptor used as the child's standard input.
 * @param stdout_fd Caller file descriptor used as the child's standard output.
 * @param stderr_fd Caller file descriptor used as the child's standard error.
 * @return Positive child PID on success, or a negative errno value on failure.
 */
int64_t userland_spawn_path_argv_with_fds(const char *path,
                                          const char *const argv[],
                                          const char *const envp[],
                                          int stdin_fd, int stdout_fd,
                                          int stderr_fd)
{
    char task_name[SCHED_TASK_NAME_LEN];
    struct exec_launch launch;
    uint32_t parent = sched_current_pid();
    int64_t pid;
    int ret;
    if (!path || !path[0]) return -22;
    task_name_from_path(path, task_name, sizeof(task_name));
    ret = build_exec_launch(&launch, path, argv, envp);
    if (ret < 0) return ret;
    pid = spawn_path_internal(path, task_name, &launch, parent, 0,
                              stdin_fd, stdout_fd, stderr_fd);
    if (pid > 0) {
        console_debug("[reliefnt] spawn path=%s pid=%u parent=%u fds=%d,%d,%d\n",
                       path, (unsigned)pid, parent, stdin_fd, stdout_fd, stderr_fd);
    }
    return pid;
}

/**
 * @brief Spawn path as a child of parent_pid with the given user identity/session.
 * @return PID or negative errno, including EAGAIN on cgroup quota denial.
 */
int64_t userland_spawn_path_argv_for_user(const char *path,
                                          const char *const argv[],
                                          const char *const envp[],
                                          uint32_t parent_pid,
                                          const struct reliefos_user_info *user,
                                          uint32_t session_id)
{
    char task_name[SCHED_TASK_NAME_LEN];
    struct exec_launch launch;
    int64_t pid;
    int ret;

    if (!path || !path[0] || !user || !user->uid || !session_id) {
        return -22;
    }
    task_name_from_path(path, task_name, sizeof(task_name));
    if (!task_name[0]) {
        return -22;
    }
    ret = build_exec_launch(&launch, path, argv, envp);
    if (ret < 0) {
        return ret;
    }
    pid = spawn_path_internal_ex(path, task_name, &launch, parent_pid, 0, -1, -1, -1, 0);
    if (pid > 0) {
        sched_set_task_identity((uint32_t)pid, user, session_id);
        ret=userland_bind_pending_image(sched_find((uint32_t)pid),path);
        if(ret<0){sched_exit((uint32_t)pid,127);return ret;}
        ret = sched_publish_user_task((uint32_t)pid);
        if (ret < 0) { sched_exit((uint32_t)pid, 127); return ret; }
        console_debug("[reliefnt] spawn trusted path=%s pid=%u parent=%u user=%u\n",
                       path, (unsigned)pid, parent_pid, user->uid);
    }
    return pid;
}

/**
 * @brief Spawn path with no argv/envp.
 */
int64_t userland_spawn_path(const char *path)
{
    return userland_spawn_path_argv(path, 0, 0);
}

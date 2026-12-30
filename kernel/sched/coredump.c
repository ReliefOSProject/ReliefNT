/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include "internal.h"
#include <reliefnt/coredump.h>
#include <reliefnt/exec_file.h>
#include <reliefnt/storage_context.h>
#include <reliefnt/swap.h>
#include <reliefnt/x86_user.h>
#include <linux/mman.h>
#include <linux/ptrace.h>

enum {
    ELF_ET_CORE = 4,
    ELF_X86_64 = 62,
    ELF_PT_LOAD = 1,
    ELF_PT_NOTE = 4,
    ELF_PN_XNUM = 0xffff,
    ELF_NT_PRPSINFO = 3,
    ELF_NT_AUXV = 6,
    ELF_NT_SIGINFO = 0x53494749,
    ELF_NT_FILE = 0x46494c45,
    CORE_PAGE = 4096,
    CORE_BATCH_PAGES = 8,
};

struct core_prstatus {
    int32_t signal, code, error;
    int16_t current_signal;
    uint64_t pending, blocked;
    int32_t tid, parent, group, session;
    struct linux_timeval user, system, child_user, child_system;
    struct linux_user_regs regs;
    int32_t fpvalid;
};

struct core_prpsinfo {
    uint8_t state, state_name, zombie;
    int8_t nice;
    uint64_t flags;
    uint32_t uid, gid;
    int32_t pid, parent, group, session;
    char command[16], arguments[80];
};

struct core_note {
    uint32_t namesz, descsz, type;
    char name[8];
};

struct core_section {
    uint32_t name, type;
    uint64_t flags, address, offset, size;
    uint32_t link, info;
    uint64_t alignment, entry_size;
};

struct core_buffer {
    uint8_t *data;
    size_t size, capacity;
};

struct core_segment {
    struct elf64_phdr phdr;
    struct path backing;
    uint64_t file_offset, file_limit;
};

struct core_dump {
    struct task_struct *owner;
    struct linux_siginfo signal;
    struct path path;
    struct vfs_open_file *file;
    bool opened;
    struct core_segment *segments;
    struct core_buffer headers;
    struct core_section extended_count;
    uint32_t count, segment;
    uint64_t position, end, written, core_limit, file_limit, mm_revision;
    uint8_t buffer[CORE_PAGE];
};

_Static_assert(sizeof(struct core_prstatus) == 336, "Linux x86-64 NT_PRSTATUS");
_Static_assert(__builtin_offsetof(struct core_prstatus, regs) == 112, "Linux x86-64 gregset");
_Static_assert(sizeof(struct core_prpsinfo) == 136, "Linux x86-64 NT_PRPSINFO");
_Static_assert(sizeof(struct core_section) == 64, "ELF64 section header");

/** @brief Append a zeroed span to a temporary ELF buffer.
 * @param buffer Owned growable byte buffer. @param length Requested bytes.
 * @return Borrowed appended span, or NULL with the buffer unchanged.
 */
static void *core_buffer_append(struct core_buffer *buffer, size_t length)
{
    if (!length || length > SIZE_MAX - buffer->size) return NULL;
    size_t required = buffer->size + length;
    if (buffer->capacity < required) {
        size_t capacity = buffer->capacity ? buffer->capacity : CORE_PAGE;
        while (required > capacity && capacity <= SIZE_MAX / 2) capacity *= 2;
        if (required > capacity) return NULL;
        uint8_t *data = kernel_malloc(capacity);
        if (!data) return NULL;
        if (buffer->size) __builtin_memcpy(data, buffer->data, buffer->size);
        kernel_free(buffer->data);
        buffer->data = data;
        buffer->capacity = capacity;
    }
    void *span = buffer->data + buffer->size;
    __builtin_memset(span, 0, length);
    buffer->size = required;
    return span;
}

/** @brief Append one aligned Linux ELF note.
 * @param notes Output buffer. @param type Native ELF note type.
 * @param data Initialized descriptor bytes. @param length Descriptor length.
 * @return True after publishing the note, false on overflow or allocation failure.
 */
static bool core_note_append(struct core_buffer *notes, uint32_t type,
                             const void *data, size_t length)
{
    if (length > UINT32_MAX) return false;
    struct core_note *note = core_buffer_append(notes, sizeof(*note) + ((length + 3) & ~3UL));
    if (!note) return false;
    const char *name = type == LINUX_NT_X86_XSTATE ? "LINUX" : "CORE";
    *note = (struct core_note){.namesz = (uint32_t)__builtin_strlen(name) + 1,
                               .descsz = (uint32_t)length, .type = type};
    __builtin_memcpy(note->name, name, note->namesz);
    __builtin_memcpy(note + 1, data, length);
    return true;
}

/** @brief Convert scheduler CPU ticks to an ELF note timeval.
 * @param ticks Accounted CPU time. @return Native seconds and microseconds.
 */
static struct linux_timeval core_timeval(uint64_t ticks)
{
    return (struct linux_timeval){ticks / RELIEFNT_TICK_HZ,
        (ticks % RELIEFNT_TICK_HZ) * (1000000 / RELIEFNT_TICK_HZ)};
}

/** @brief Append the retired thread's register notes.
 * @param dump Live dump retaining this thread. @param task Quiescent thread.
 * @return True after all register notes were emitted.
 */
static bool core_thread_notes(struct core_dump *dump, struct task_struct *task)
{
    struct pid_namespace *pid_ns = dump->owner->pid_ns;
    struct core_prstatus note = {
        .signal = dump->signal.signo, .current_signal = dump->signal.signo,
        .pending = sched_task_pending(task), .blocked = task->blocked_signals,
        .tid = pid_namespace_task_nr(task, pid_ns), .parent = pid_namespace_parent_nr(task, pid_ns),
        .group = pid_namespace_group_nr(pid_ns, task->process_group),
        .session = pid_namespace_group_nr(pid_ns, task->process_session),
        .user = core_timeval(task->cpu_user_ticks), .system = core_timeval(task->cpu_system_ticks),
        .fpvalid = 1,
    };
    x86_user_regs_export(task, &note.regs);
    if (!core_note_append(&dump->headers, LINUX_NT_PRSTATUS, &note, sizeof(note))) return false;
    x86_user_fpu_export(task, dump->buffer, false);
    if (!core_note_append(&dump->headers, LINUX_NT_PRFPREG, dump->buffer,
                          RELIEFNT_FPU_LEGACY_STATE_SIZE)) return false;
    if (!arch_fpu_xstate_mask()) return true;
    x86_user_fpu_export(task, dump->buffer, true);
    return core_note_append(&dump->headers, LINUX_NT_X86_XSTATE, dump->buffer, arch_fpu_state_size());
}

/** @brief Borrow the actual retained path behind an ordinary file mapping.
 * @param vma Snapshot member. @return Backing path or NULL.
 */
static const struct path *core_vma_path(const struct task_vma *vma)
{
    return vma->mapping_file ? &vma->mapping_file->filp.f_path : vfs_exec_source_path(vma->exec_source);
}

/** @brief Build the file mapping notes from held VMA paths in the victim's root.
 * @param dump Live dump with the sorted mappings. @return True on success.
 */
static bool core_file_note(struct core_dump *dump)
{
    struct core_buffer files = {0};
    size_t reserved = 2 * sizeof(uint64_t) + dump->count * 3ULL * sizeof(uint64_t);
    if (!core_buffer_append(&files, reserved)) return false;
    struct task_fs_paths *paths = sched_task_paths(dump->owner);
    uint64_t count = 0;
    bool ok = false;
    for (uint32_t i = 0; i < dump->count; ++i) {
        const struct core_segment *segment = &dump->segments[i];
        const struct path *path = &segment->backing;
        if (!vfs_path_node(path)) continue;
        if (vfs_path_format_link(paths->ns, &paths->root, path, (char *)dump->buffer,
                                 sizeof(dump->buffer))) continue;
        size_t length = __builtin_strlen((char *)dump->buffer) + 1;
        void *name = core_buffer_append(&files, length);
        if (!name) goto out;
        __builtin_memcpy(name, dump->buffer, length);
        uint64_t *record = (uint64_t *)files.data + 2 + 3 * count++;
        record[0] = segment->phdr.p_vaddr;
        record[1] = segment->phdr.p_vaddr + segment->phdr.p_memsz;
        record[2] = segment->file_offset / CORE_PAGE;
    }
    size_t used = (2 + 3 * count) * sizeof(uint64_t);
    ((uint64_t *)files.data)[0] = count;
    ((uint64_t *)files.data)[1] = CORE_PAGE;
    __builtin_memmove(files.data + used, files.data + reserved, files.size - reserved);
    ok = !count || core_note_append(&dump->headers, ELF_NT_FILE, files.data,
                                    used + files.size - reserved);
out:
    kernel_free(files.data);
    return ok;
}

/** @brief Choose the byte range dumped for a VMA using the default Linux filter.
 * @param task Crashing thread. @param vma Stable, nonempty mapping.
 * @return Bytes from the start of the mapping to include in its load segment.
 */
static uint64_t core_vma_size(struct task_struct *task, const struct task_vma *vma)
{
    uint64_t length = vma->end - vma->start;
    if (vma->flags & TASK_VMA_FLAG_VDSO) return length;
    if (vma->flags & (TASK_VMA_FLAG_DEVICE | TASK_VMA_FLAG_VVAR | TASK_VMA_FLAG_DONTDUMP)) return 0;
    if (vma->flags & (TASK_VMA_FLAG_ANON | TASK_VMA_FLAG_SYSV_SHM)) return length;
    const struct path *path = core_vma_path(vma);
    struct kstat stat;
    if (vma->flags & TASK_VMA_FLAG_SHARED)
        return path && !vfs_path_stat(path, &stat) && !stat.nlink ? length : 0;
    if ((vma->flags & TASK_VMA_FLAG_DYNAMIC_LOAD) && (vma->prot & LINUX_PROT_WRITE))
        return length;
    if (vma->flags & TASK_VMA_FLAG_FILE) {
        /* A private file view with a modified leaf has anonymous contents. */
        uint64_t page, flags;
        for (uint64_t start = vma->start;
             address_space_user_entry_next(sched_task_as(task), start, vma->end, &page, NULL, &flags);
             start = page + CORE_PAGE) {
            if (flags & RELIEFNT_PAGE_DIRTY) return length;
        }
    }
    if (vma->file_offset || !(vma->prot & LINUX_PROT_READ)) return 0;
    if (path && !vfs_path_stat(path, &stat) && (stat.mode & 0111)) return CORE_PAGE;
    uint8_t ident[4];
    uint32_t got = 0;
    if (user_copy_from_task(task, ident, vma->start, sizeof(ident)) &&
        (!path || vfs_path_read(path, 0, ident, sizeof(ident), &got) || got != sizeof(ident))) return 0;
    return __builtin_memcmp(ident, "\177ELF", sizeof(ident)) ? 0 : CORE_PAGE;
}

/** @brief Insert a retained segment in virtual-address order.
 * @param dump Live layout workspace. @param vma Explicit or synthesized stack mapping.
 */
static void core_add_segment(struct core_dump *dump, const struct task_vma *vma)
{
    uint32_t i = dump->count++;
    while (i && dump->segments[i - 1].phdr.p_vaddr > vma->start) {
        dump->segments[i] = dump->segments[i - 1];
        --i;
    }
    struct core_segment *segment = &dump->segments[i];
    *segment = (struct core_segment){
        .file_offset = vma->file_offset, .file_limit = vma->file_limit,
        .phdr = {
            .p_type = ELF_PT_LOAD,
            .p_flags = ((vma->prot & LINUX_PROT_READ) ? 4u : 0) |
                ((vma->prot & LINUX_PROT_WRITE) ? 2u : 0) |
                ((vma->prot & LINUX_PROT_EXEC) ? 1u : 0),
            .p_vaddr = vma->start, .p_filesz = core_vma_size(dump->owner, vma),
            .p_memsz = vma->end - vma->start, .p_align = CORE_PAGE,
        },
    };
    vfs_path_get(core_vma_path(vma), &segment->backing);
}

/** @brief Snapshot virtual mappings and build a GDB-readable ELF header and notes.
 * @param dump Quiescent process whose resources are retained. @return Zero or errno.
 */
static int core_build_layout(struct core_dump *dump)
{
    struct task_struct *task = dump->owner;
    struct task_address_space_state *mm = sched_task_mm(task);
    uint32_t capacity = sched_task_vma_capacity(task);
    if (capacity >= (UINT32_MAX - 1) / 2) return -LINUX_EOVERFLOW;
    dump->segments = kernel_malloc((2ULL * capacity + 1) * sizeof(*dump->segments));
    if (!dump->segments) return -LINUX_ENOMEM;
    for (uint32_t i = 0; i < capacity; ++i) {
        struct task_vma *vma = sched_task_vma_at(task, i);
        if (vma && vma->used && vma->start < vma->end) core_add_segment(dump, vma);
    }
    /* The initial stack may have no VMA except where an operation changed
     * the metadata of an explicit subrange. Synthesize its uncovered parts. */
    uint64_t top = mm->initial_stack_top ? mm->initial_stack_top : task->stack_top;
    uint64_t low = mm->initial_stack_low ? mm->initial_stack_low : task->stack_low;
    for (uint32_t i = 0; low && low < top; ++i) {
        const struct elf64_phdr *phdr = i < dump->count ? &dump->segments[i].phdr : NULL;
        uint64_t next = phdr && phdr->p_vaddr < top ? phdr->p_vaddr : top;
        uint64_t after = phdr ? phdr->p_vaddr + phdr->p_memsz : top;
        if (low < next) {
            struct task_vma stack = {.start = low, .end = next, .flags = TASK_VMA_FLAG_ANON,
                                      .prot = LINUX_PROT_READ | LINUX_PROT_WRITE};
            core_add_segment(dump, &stack);
            ++i;
        }
        if (after > low) low = after;
    }
    dump->mm_revision = mm_context_vma_revision(sched_task_as(task));

    uint32_t phcount = dump->count + 1;
    size_t phbytes = phcount * sizeof(struct elf64_phdr);
    size_t note_offset = sizeof(struct elf64_ehdr) + phbytes;
    if (!core_buffer_append(&dump->headers, note_offset) || !core_thread_notes(dump, task))
        return -LINUX_ENOMEM;
    struct core_prpsinfo info = {
        .state_name = 'R', .nice = task_nice(task),
        .uid = user_namespace_id_from_kernel_munged(task->user_ns, false, task->uid),
        .gid = user_namespace_id_from_kernel_munged(task->user_ns, true, task->gid),
        .pid = pid_namespace_tgid_nr(task, task->pid_ns),
        .parent = pid_namespace_parent_nr(task, task->pid_ns),
        .group = pid_namespace_group_nr(task->pid_ns, task->process_group),
        .session = pid_namespace_group_nr(task->pid_ns, task->process_session),
    };
    task_copy_identity_text(info.command, sizeof(info.command), task->name);
    uint64_t args = mm->arg_end >= mm->arg_start ? mm->arg_end - mm->arg_start : 0;
    if (args > sizeof(info.arguments) - 1) args = sizeof(info.arguments) - 1;
    if (!user_copy_from_task(task, info.arguments, mm->arg_start, args)) {
        for (uint64_t i = 0; i < args; ++i)
            if (!info.arguments[i]) info.arguments[i] = ' ';
    }
    if (!core_note_append(&dump->headers, ELF_NT_PRPSINFO, &info, sizeof(info)) ||
        !core_note_append(&dump->headers, ELF_NT_SIGINFO, &dump->signal, sizeof(dump->signal)) ||
        !core_note_append(&dump->headers, ELF_NT_AUXV, mm->saved_auxv, mm->saved_auxv_bytes) ||
        !core_file_note(dump)) return -LINUX_ENOMEM;
    for (uint32_t i = 0; i < task_count; ++i) {
        if (tasks[i] != task && tasks[i]->core_dump == dump && !core_thread_notes(dump, tasks[i]))
            return -LINUX_ENOMEM;
    }

    struct elf64_ehdr *ehdr = (struct elf64_ehdr *)dump->headers.data;
    *ehdr = (struct elf64_ehdr){.e_ident = {0x7f, 'E', 'L', 'F', 2, 1, 1},
        .e_type = ELF_ET_CORE, .e_machine = ELF_X86_64, .e_version = 1,
        .e_phoff = sizeof(*ehdr), .e_ehsize = sizeof(*ehdr),
        .e_phentsize = sizeof(struct elf64_phdr), .e_phnum = phcount};
    struct elf64_phdr *phdr = (struct elf64_phdr *)(ehdr + 1);
    phdr[0] = (struct elf64_phdr){.p_type = ELF_PT_NOTE, .p_offset = note_offset,
                                 .p_filesz = dump->headers.size - note_offset, .p_align = 4};
    uint64_t offset = (dump->headers.size + CORE_PAGE - 1) & ~(uint64_t)(CORE_PAGE - 1);
    for (uint32_t i = 0; i < dump->count; ++i) {
        dump->segments[i].phdr.p_offset = offset;
        phdr[i + 1] = dump->segments[i].phdr;
        offset += phdr[i + 1].p_filesz;
    }
    if (phcount >= ELF_PN_XNUM) {
        ehdr->e_phnum = ELF_PN_XNUM;
        ehdr->e_shoff = offset;
        ehdr->e_shentsize = sizeof(dump->extended_count);
        ehdr->e_shnum = 1;
        dump->extended_count.info = phcount;
        offset += sizeof(dump->extended_count);
    }
    dump->end = offset;
    return 0;
}

/** @brief Create a private core file using the dying task's actual cwd and DAC.
 * @param dump Dump whose owner still retains its mount paths. @return Zero or errno.
 */
static int core_open(struct core_dump *dump)
{
    struct task_struct *task = dump->owner;
    struct mnt_namespace *ns = sched_task_namespace(task);
    int rc = 0;
    if (!vfs_path_node(&dump->path)) {
        struct vfs_lookup_result parent = {0};
        rc = resolve_kernel_object_at_flags(ns, task, LINUX_AT_FDCWD, "core", false, false,
                                            VFS_LOOKUP_PARENT, &parent);
        if (rc) return rc;
        struct path existing = {0};
        rc = vfs_path_lookup_child(&parent.path, parent.last, &existing);
        if (!rc) {
            rc = syscall_mutation_parent(task, &parent.path, &existing);
            if (!rc) rc = vfs_path_remove(ns, &existing, false);
        } else if (rc == -LINUX_ENOENT) rc = 0;
        vfs_path_put(&existing);
        struct reliefos_permissions mode;
        if (!rc) rc = syscall_creation_mode(task, &parent.path, S_IFREG, 0600, &mode);
        if (!rc) rc = vfs_path_create_masked(&parent.path, parent.last, S_IFREG, &mode,
                                             NULL, 0, *sched_task_umask(task), &dump->path);
        vfs_path_put(&parent.path);
    }
    struct kstat stat;
    if (!rc) rc = vfs_path_stat(&dump->path, &stat);
    if (!rc && ((stat.mode & S_IFMT) != S_IFREG || stat.nlink != 1 ||
        stat.uid.val != task->fsuid || (stat.mode & 0677) != 0600)) rc = -LINUX_EACCES;
    if (!rc) rc = vfs_path_write_get(&dump->path);
    if (rc) return rc;
    rc = vfs_file_open(&dump->path, LINUX_O_WRONLY | LINUX_O_LARGEFILE, &dump->file);
    if (rc) vfs_path_write_put(&dump->path);
    else dump->opened = true;
    return rc;
}

/** @brief Extend the core at the current offset without exceeding either limit.
 * @param dump Retained regular output. @param data Buffer at the current offset.
 * @param length Bytes left at this offset. @return Zero for progress or errno.
 */
static int core_write(struct core_dump *dump, const void *data, uint32_t length)
{
    uint64_t bytes_left = dump->core_limit - dump->written;
    uint64_t space_left = dump->position < dump->file_limit ? dump->file_limit - dump->position : 0;
    if (length > bytes_left || length > space_left) return -LINUX_EFBIG;
    uint32_t written = 0;
    int rc = dump->file ? vfs_file_write(dump->file, dump->position, data, length, &written) :
        vfs_path_write(&dump->path, dump->position, data, length, &written);
    dump->position += written;
    dump->written += written;
    return rc ? rc : written ? 0 : -LINUX_EIO;
}

/** @brief Fetch one file-backed page that has not yet been faulted into the MM.
 * @param dump Live dump with a reusable page buffer. @param segment Backed mapping.
 * @param address Page-aligned address. @return Success, retry or provider failure.
 */
static int core_read_file(struct core_dump *dump, const struct core_segment *segment, uint64_t address)
{
    uint64_t offset = address - segment->phdr.p_vaddr + segment->file_offset;
    uint32_t size = CORE_PAGE, got;
    __builtin_memset(dump->buffer, 0, sizeof(dump->buffer));
    if (segment->file_limit && offset >= segment->file_limit) return 0;
    if (segment->file_limit && size > segment->file_limit - offset) size = segment->file_limit - offset;
    return vfs_path_read(&segment->backing, offset, dump->buffer, size, &got);
}

/** @brief Write a bounded batch of resident, swapped or file-backed core pages.
 * @param dump Retained synchronous core writer.
 * @return One when done, zero at the per-step budget, or negative errno.
 */
static int core_write_step(struct core_dump *dump)
{
    struct mm_struct *as = sched_task_as(dump->owner);
    /* A CLONE_VM peer outside the dumped thread group can still edit an MM. */
    if (mm_context_vma_revision(as) != dump->mm_revision) return -LINUX_EINTR;
    if (dump->position < dump->headers.size) {
        uint64_t left = dump->headers.size - dump->position;
        return core_write(dump, dump->headers.data + dump->position,
                          left < CORE_PAGE ? left : CORE_PAGE);
    }
    for (unsigned i = 0; i < CORE_BATCH_PAGES && dump->segment < dump->count; ++i) {
        const struct core_segment *segment = &dump->segments[dump->segment];
        const struct elf64_phdr *phdr = &segment->phdr;
        if (dump->position < phdr->p_offset) dump->position = phdr->p_offset;
        if (dump->position >= phdr->p_offset + phdr->p_filesz) {
            ++dump->segment;
            continue;
        }
        uint64_t address = phdr->p_vaddr + dump->position - phdr->p_offset;
        uint32_t skip = address & (CORE_PAGE - 1);
        address -= skip;
        bool backed = vfs_path_node(&segment->backing) != NULL;
        if (!backed && !skip) {
            uint64_t next;
            if (!address_space_user_entry_next(as, address, phdr->p_vaddr + phdr->p_filesz,
                                               &next, NULL, NULL)) {
                dump->position = phdr->p_offset + phdr->p_filesz;
                ++dump->segment;
                continue;
            }
            dump->position += next - address;
            address = next;
        }
        int rc = swap_prepare_user_cleanup(dump->owner, address, CORE_PAGE, false);
        if (rc == SWAP_STORAGE_CONTENDED) return -LINUX_EAGAIN;
        if (rc < 0) return rc;
        uint64_t phys = address_space_user_page_phys(as, address);
        const void *page = phys ? mm_phys_to_virt(phys) : NULL;
        if (page) {
            if (address_space_user_page_is_device(as, address))
                return -LINUX_EFAULT;
            __builtin_memcpy(dump->buffer, page, CORE_PAGE);
            page = dump->buffer;
        } else if (backed) {
            rc = core_read_file(dump, segment, address);
            if (rc) return rc;
            page = dump->buffer;
        }
        if (page) {
            rc = core_write(dump, (const uint8_t *)page + skip, CORE_PAGE - skip);
            if (rc) return rc;
        } else dump->position += CORE_PAGE - skip;
    }
    if (dump->segment != dump->count) return 0;
    if (dump->extended_count.info) {
        uint64_t offset = dump->end - sizeof(dump->extended_count);
        if (dump->position < offset) dump->position = offset;
        uint64_t consumed = dump->position - offset;
        if (consumed < sizeof(dump->extended_count))
            return core_write(dump, (const uint8_t *)&dump->extended_count + consumed,
                              sizeof(dump->extended_count) - consumed);
    }
    /* Sparse positions can exist beyond the last actual write. */
    const uint8_t zero = 0;
    struct kstat stat;
    int rc = vfs_path_stat(&dump->path, &stat);
    if (rc) return rc;
    if ((uint64_t)stat.size < dump->end) {
        dump->position = dump->end - 1;
        rc = core_write(dump, &zero, 1);
    }
    return rc ? rc : 1;
}

/** @brief Check whether a native regular-file dump is admissible.
 * @param task Signal recipient under execution ownership. @return True if enabled.
 */
static bool core_enabled(struct task_struct *task)
{
    return !task->core_dump && sched_task_limits(task)->core.rlim_cur >= CORE_PAGE &&
        !sched_task_mm(task)->nondumpable && sched_task_namespace(task);
}

/** @copydoc coredump_defer_signal */
bool coredump_defer_signal(struct task_struct *task)
{
    if (!core_enabled(task)) return false;
    sched_wake_fatal(task);
    return true;
}

/** @copydoc coredump_start */
void coredump_start(struct task_struct *task, const struct trap_frame *frame,
                    const struct linux_siginfo *info)
{
    if (!frame || (frame->cs & 3u) != 3u || !core_enabled(task)) return;
    struct task_rlimit_state *limits = sched_task_limits(task);
    struct core_dump *dump = kernel_malloc(sizeof(*dump));
    if (!dump) return;
    *dump = (struct core_dump){.owner = task, .signal = *info,
        .core_limit = limits->core.rlim_cur, .file_limit = limits->fsize.rlim_cur};
    task->frame = *frame;
    uint32_t tgid = sched_task_tgid(task);
    for (uint32_t i = 0; i < task_count; ++i)
        if (tasks[i]->state != TASK_EXITED && sched_task_tgid(tasks[i]) == tgid)
            tasks[i]->core_dump = dump;
}

/** @copydoc coredump_capture */
void coredump_capture(struct task_struct *task, const struct trap_frame *frame)
{
    if (!frame || (frame->cs & 3u) != 3u || task == task->core_dump->owner) return;
    task->frame = *frame;
    arch_fpu_save(sched_task_fpu_state(task));
}

/** @copydoc coredump_release_ready */
bool coredump_release_ready(struct task_struct *task)
{
    struct core_dump *dump = task->core_dump;
    if (!kernel_execution_is_outermost()) return false;
    for (uint32_t i = 0; i < task_count; ++i)
        if (tasks[i]->core_dump == dump && tasks[i]->running_cpu != SCHED_CPU_NONE) return false;
    struct storage_io_context stored;
    storage_kernel_context_enter(&stored);
    int rc = 0;
    const char *stage = "layout";
    if (!dump->headers.data) {
        for (uint32_t i = 0; i < task_count; ++i) {
            if (tasks[i]->core_dump != dump) continue;
            storage_drain_task_io(tasks[i]->pid);
            task_lookup_scope_cancel(tasks[i]);
        }
        rc = core_build_layout(dump);
    }
    if (!rc && !dump->opened) {
        stage = "open";
        rc = core_open(dump);
    }
    if (!rc) {
        stage = "write";
        rc = core_write_step(dump);
    }
    if (!rc || rc == -LINUX_EAGAIN) {
        storage_kernel_context_leave(&stored);
        return false;
    }
    if (dump->opened) {
        vfs_file_close(dump->file);
        vfs_path_write_put(&dump->path);
    }
    vfs_path_put(&dump->path);
    storage_kernel_context_leave(&stored);
    bool dumped = rc > 0 || (rc == -LINUX_EFBIG && dump->written >= sizeof(struct elf64_ehdr));
    if (!dumped)
        console_debug("[reliefnt] core dump pid=%u stage=%s result=%d bytes=%llu\n",
                      dump->owner->pid, stage, rc, (unsigned long long)dump->written);
    uint32_t tgid = sched_task_tgid(dump->owner);
    struct task_struct *leader = sched_find(tgid);
    if (leader) leader->core_dumped = dumped;
    for (uint32_t i = 0; i < task_count; ++i) {
        if (tasks[i]->core_dump != dump) continue;
        tasks[i]->core_dumped = dumped;
        tasks[i]->core_dump = NULL;
    }
    for (uint32_t i = 0; i < dump->count; ++i) vfs_path_put(&dump->segments[i].backing);
    kernel_free(dump->segments);
    kernel_free(dump->headers.data);
    kernel_free(dump);
    return true;
}

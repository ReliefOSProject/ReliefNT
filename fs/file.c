/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/file.h>
#include <linux/cred.h>
#include <linux/err.h>
#include <linux/kdev_t.h>
#include <linux/slab.h>
#include <reliefnt/chrdev.h>
#include <reliefnt/mount.h>
#include <linux/export.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/proc_stats.h>

#include <linux/fdtable.h>
#include <linux/string.h>

/** @brief Allocate a file table with an embedded one-word descriptor bitmap. */
struct files_struct *alloc_files(void)
{
    struct files_struct *files = kzalloc(sizeof(*files), GFP_KERNEL_ACCOUNT);
    if (!files) return NULL;
    atomic_set(&files->count, 1);
    spin_lock_init(&files->file_lock);
    files->fdtab = (struct fdtable){
        .max_fds = NR_OPEN_DEFAULT, .fd = files->fd_array,
        .open_fds = files->open_fds_init, .close_on_exec = files->close_on_exec_init,
        .full_fds_bits = files->full_fds_bits_init,
    };
    files->fdt = &files->fdtab;
    return files;
}

unsigned int sysctl_nr_open = 1024 * 1024;
unsigned int sysctl_nr_open_min = BITS_PER_LONG;
unsigned int sysctl_nr_open_max = __INT_MAX__ & ~(BITS_PER_LONG - 1U);

static struct fdtable *alloc_fdtable(unsigned int nr)
{
    unsigned int size = NR_OPEN_DEFAULT;
    unsigned int limit = READ_ONCE(sysctl_nr_open);
    if (nr >= limit) return ERR_PTR(-EMFILE);
    while (size <= nr) size <<= 1;
    if (size > limit) size = (limit + BITS_PER_LONG - 1) & ~(BITS_PER_LONG - 1U);
    if (size <= nr) return ERR_PTR(-EMFILE);
    struct fdtable *fdt = kzalloc(sizeof(*fdt), GFP_KERNEL_ACCOUNT);
    if (!fdt) return ERR_PTR(-ENOMEM);
    unsigned int words = BITS_TO_LONGS(size);
    fdt->fd = kcalloc(size, sizeof(*fdt->fd), GFP_KERNEL_ACCOUNT);
    fdt->open_fds = kcalloc(2 * words + BITS_TO_LONGS(words), sizeof(unsigned long),
                             GFP_KERNEL_ACCOUNT);
    if (!fdt->fd || !fdt->open_fds) {
        kfree(fdt->open_fds);
        kfree(fdt->fd);
        kfree(fdt);
        return ERR_PTR(-ENOMEM);
    }
    fdt->close_on_exec = fdt->open_fds + words;
    fdt->full_fds_bits = fdt->close_on_exec + words;
    fdt->max_fds = size;
    return fdt;
}

static void free_fdtable(struct fdtable *fdt)
{
    kfree(fdt->open_fds);
    kfree(fdt->fd);
    kfree(fdt);
}

/* Called with file_lock held. Allocate without the spinlock and recheck
 * the live table before publishing. Open file objects never move. */
static int expand_files(struct files_struct *files, unsigned int nr)
{
    if (nr < files->fdt->max_fds) return 0;
    spin_unlock(&files->file_lock);
    struct fdtable *new = alloc_fdtable(nr);
    spin_lock(&files->file_lock);
    if (IS_ERR(new)) return PTR_ERR(new);
    struct fdtable *old = files->fdt;
    if (nr < old->max_fds) {
        free_fdtable(new);
        return 1;
    }
    unsigned int words = BITS_TO_LONGS(old->max_fds);
    memcpy(new->fd, old->fd, old->max_fds * sizeof(*old->fd));
    memcpy(new->open_fds, old->open_fds, words * sizeof(unsigned long));
    memcpy(new->close_on_exec, old->close_on_exec, words * sizeof(unsigned long));
    memcpy(new->full_fds_bits, old->full_fds_bits, BITS_TO_LONGS(words) * sizeof(unsigned long));
    WRITE_ONCE(files->fdt, new);
    if (old != &files->fdtab) free_fdtable(old);
    return 1;
}

static void __set_open_fd(unsigned int fd, struct fdtable *fdt)
{
    unsigned int word = BIT_WORD(fd);
    __set_bit(fd, fdt->open_fds);
    if (fdt->open_fds[word] == ~0ul) __set_bit(word, fdt->full_fds_bits);
}

static void __set_close_on_exec(unsigned int fd, struct fdtable *fdt, bool cloexec)
{
    if (cloexec) __set_bit(fd, fdt->close_on_exec);
    else __clear_bit(fd, fdt->close_on_exec);
}

static void __put_unused_fd(struct files_struct *files, unsigned int fd)
{
    struct fdtable *fdt = files->fdt;
    __clear_bit(fd, fdt->open_fds);
    __clear_bit(BIT_WORD(fd), fdt->full_fds_bits);
    __clear_bit(fd, fdt->close_on_exec);
    if (fd < files->next_fd) files->next_fd = fd;
}

static unsigned int find_next_fd(const struct fdtable *fdt, unsigned int start)
{
    if (start >= fdt->max_fds) return start;
    unsigned int word = BIT_WORD(start);
    unsigned long bits = ~fdt->open_fds[word] & (~0ul << (start % BITS_PER_LONG));
    while (!bits) {
        if (++word >= BIT_WORD(fdt->max_fds)) return fdt->max_fds;
        unsigned long free_words = ~fdt->full_fds_bits[BIT_WORD(word)] &
                                   (~0ul << (word % BITS_PER_LONG));
        if (!free_words) {
            word |= BITS_PER_LONG - 1;
            continue;
        }
        word = (word & ~(BITS_PER_LONG - 1)) + __builtin_ctzl(free_words);
        if (word >= BIT_WORD(fdt->max_fds)) return fdt->max_fds;
        bits = ~fdt->open_fds[word];
    }
    return word * BITS_PER_LONG + __builtin_ctzl(bits);
}

static int alloc_fd(struct files_struct *files, unsigned int start, unsigned long end,
                    unsigned int flags)
{
    if (!files) return -EBADF;
    spin_lock(&files->file_lock);
    int rc;
    for (;;) {
        unsigned int fd = find_next_fd(files->fdt, start > files->next_fd ? start : files->next_fd);
        if (fd >= end || fd >= sysctl_nr_open_max) { rc = -EMFILE; break; }
        rc = expand_files(files, fd);
        if (rc < 0) break;
        if (rc) continue;
        if (start <= files->next_fd) files->next_fd = fd + 1;
        __set_open_fd(fd, files->fdt);
        __set_close_on_exec(fd, files->fdt, flags & O_CLOEXEC);
        rc = fd;
        break;
    }
    spin_unlock(&files->file_lock);
    return rc;
}

int __get_unused_fd_flags(unsigned int flags, unsigned long nofile)
{
    struct task_struct *task = sched_current_task();
    return task ? alloc_fd(task->files, 0, nofile, flags) : -EBADF;
}

int get_unused_fd_flags(unsigned int flags)
{
    struct task_struct *task = sched_current_task();
    return task ? __get_unused_fd_flags(flags, sched_task_limits(task)->nofile.rlim_cur) : -EBADF;
}
EXPORT_SYMBOL(get_unused_fd_flags);

static void put_reserved_fd(struct files_struct *files, unsigned int fd)
{
    spin_lock(&files->file_lock);
    struct fdtable *fdt = files->fdt;
    if (fd < fdt->max_fds && !fdt->fd[fd] && fd_is_open(fd, fdt)) __put_unused_fd(files, fd);
    spin_unlock(&files->file_lock);
}

void put_unused_fd(unsigned int fd)
{
    struct task_struct *task = sched_current_task();
    if (task && task->files) put_reserved_fd(task->files, fd);
}
EXPORT_SYMBOL(put_unused_fd);

static void install_file(struct files_struct *files, unsigned int fd, struct file *file)
{
    spin_lock(&files->file_lock);
    struct fdtable *fdt = files->fdt;
    if (fd < fdt->max_fds && !fdt->fd[fd] && fd_is_open(fd, fdt)) {
        WRITE_ONCE(fdt->fd[fd], file);
        file = NULL;
    }
    spin_unlock(&files->file_lock);
    if (file) fput(file);
}

void fd_install(unsigned int fd, struct file *file)
{
    struct task_struct *task = sched_current_task();
    if (task && task->files) install_file(task->files, fd, file);
    else fput(file);
}
EXPORT_SYMBOL(fd_install);

static struct file *pick_file(struct files_struct *files, unsigned int fd)
{
    struct file *file;
    spin_lock(&files->file_lock);
    file = files_lookup_fd_locked(files, fd);
    if (file) {
        WRITE_ONCE(files->fdt->fd[fd], NULL);
        __put_unused_fd(files, fd);
    }
    spin_unlock(&files->file_lock);
    return file;
}

struct file *file_close_fd(unsigned int fd)
{
    struct task_struct *task = sched_current_task();
    return task && task->files ? pick_file(task->files, fd) : NULL;
}
EXPORT_SYMBOL(file_close_fd);

static int close_file(struct task_struct *task, struct file *file)
{
    if (!file) return -EBADF;
    struct task_file *desc = task_file_from_filp(file);
    syscall_record_locks_close(task, desc);
    int rc = task_file_put_result(desc);
    task_socket_collect();
    return rc;
}

int close_fd(unsigned int fd)
{
    return close_file(sched_current_task(), file_close_fd(fd));
}
EXPORT_SYMBOL(close_fd);

void task_discard_file_fd(struct task_struct *task, int fd)
{
    if (task && task->files && fd >= 0)
        (void)close_file(task, pick_file(task->files, fd));
}
EXPORT_SYMBOL(task_discard_file_fd);

static int do_dup2(struct task_struct *task, struct file *file, unsigned int fd, unsigned int flags)
{
    struct files_struct *files = task->files;
    if (fd >= sched_task_limits(task)->nofile.rlim_cur || fd >= sysctl_nr_open_max) return -EBADF;
    spin_lock(&files->file_lock);
    int rc = expand_files(files, fd);
    if (rc < 0) goto out;
    struct fdtable *fdt = files->fdt;
    struct file *old = fdt->fd[fd];
    if (!old && fd_is_open(fd, fdt)) {
        rc = -EBUSY;
        goto out;
    }
    WRITE_ONCE(fdt->fd[fd], get_file(file));
    __set_open_fd(fd, fdt);
    __set_close_on_exec(fd, fdt, flags & O_CLOEXEC);
    spin_unlock(&files->file_lock);
    if (old) (void)close_file(task, old);
    return fd;
out:
    spin_unlock(&files->file_lock);
    return rc;
}

int replace_fd(unsigned int fd, struct file *file, unsigned int flags)
{
    if (!file) return close_fd(fd);
    return do_dup2(sched_current_task(), file, fd, flags);
}

int task_dup2_fd(struct task_struct *task, int old_fd, int new_fd)
{
    struct task_file *source = task_file_for_fd(task, old_fd);
    if (!source) return -EBADF;
    return old_fd == new_fd ? new_fd : do_dup2(task, &source->filp, new_fd, 0);
}

int task_fd_descriptor_flags(struct task_struct *task, int fd)
{
    if (!task || !task->files) return -EBADF;
    struct files_struct *files = task->files;
    spin_lock(&files->file_lock);
    int flags = files_lookup_fd_locked(files, fd) ? (int)close_on_exec(fd, files) : -EBADF;
    spin_unlock(&files->file_lock);
    return flags;
}

int task_fd_set_descriptor_flags(struct task_struct *task, int fd, uint32_t flags)
{
    if (!task || !task->files) return -EBADF;
    struct files_struct *files = task->files;
    spin_lock(&files->file_lock);
    struct file *file = files_lookup_fd_locked(files, fd);
    if (file) __set_close_on_exec(fd, files->fdt, flags & 1);
    spin_unlock(&files->file_lock);
    return file ? 0 : -EBADF;
}

void set_close_on_exec(unsigned int fd, int flag)
{
    (void)task_fd_set_descriptor_flags(sched_current_task(), fd, !!flag);
}

bool get_close_on_exec(unsigned int fd)
{
    return task_fd_descriptor_flags(sched_current_task(), fd) > 0;
}

int task_unused_fd(struct task_struct *task, int minimum)
{
    if (!task || !task->files || minimum < 0) return -EINVAL;
    struct files_struct *files = task->files;
    spin_lock(&files->file_lock);
    unsigned int start = (unsigned int)minimum;
    unsigned int fd = find_next_fd(files->fdt, start > files->next_fd ? start : files->next_fd);
    spin_unlock(&files->file_lock);
    return fd < sched_task_limits(task)->nofile.rlim_cur && fd < sysctl_nr_open_max ? (int)fd : -EMFILE;
}

int task_can_allocate_fd(const struct task_struct *task)
{
    return task_unused_fd((struct task_struct *)task, 0) >= 0;
}

int task_allocate_fd(struct task_struct *task, int minimum, struct task_file **slot)
{
    if (!task || !task->files || minimum < 0) return -EINVAL;
    if (file_max_reached()) return -ENFILE;
    int fd = alloc_fd(task->files, minimum, sched_task_limits(task)->nofile.rlim_cur, 0);
    if (fd < 0) return fd;
    struct task_file *desc = kzalloc(sizeof(*desc), GFP_KERNEL_ACCOUNT);
    if (!desc || !(desc->filp.f_cred = get_task_cred(task))) {
        kfree(desc);
        put_reserved_fd(task->files, fd);
        return -ENOMEM;
    }
    atomic_long_set(&desc->filp.f_count, 1);
    desc->used = desc->proc_counted = true;
    proc_account_file(1);
    install_file(task->files, fd, &desc->filp);
    if (slot) *slot = desc;
    return fd;
}
EXPORT_SYMBOL(task_allocate_fd);

int task_install_fd_reference(struct task_struct *task, int minimum, struct task_file *source,
                              uint32_t fd_flags)
{
    if (!task || !task->files || !source || !source->used) return -EBADF;
    if (minimum < 0) return -EINVAL;
    int fd = alloc_fd(task->files, minimum, sched_task_limits(task)->nofile.rlim_cur,
                      fd_flags & 1 ? O_CLOEXEC : 0);
    if (fd >= 0) install_file(task->files, fd, get_file(&source->filp));
    return fd;
}
EXPORT_SYMBOL(task_install_fd_reference);

struct task_file *task_file_for_fd(struct task_struct *task, int fd)
{
    if (!task || !task->files || fd < 0) return NULL;
    struct files_struct *files = task->files;
    spin_lock(&files->file_lock);
    struct file *file = files_lookup_fd_locked(files, fd);
    spin_unlock(&files->file_lock);
    return file ? task_file_from_filp(file) : NULL;
}
EXPORT_SYMBOL(task_file_for_fd);

int syscall_inherit_task_fds(struct task_struct *parent, struct task_struct *child,
                             int stdin_fd, int stdout_fd, int stderr_fd)
{
    const int requested[] = {stdin_fd, stdout_fd, stderr_fd};
    if (!child || !child->files) return -EINVAL;
    for (unsigned int i = 0; i < 3; i++) {
        if (requested[i] < 0) continue;
        struct task_file *src = task_file_for_fd(parent, requested[i]);
        if (!src) return -EBADF;
        int rc = do_dup2(child, &src->filp, i, 0);
        if (rc < 0) return rc;
    }
    return 0;
}

/** @brief Duplicate installed files only. Pending reservations stay with the source. */
struct files_struct *dup_fd(struct files_struct *old, struct fd_range *punch)
{
    struct files_struct *new = alloc_files();
    if (!new) return ERR_PTR(-ENOMEM);
    if (!old) return new;
    for (;;) {
        spin_lock(&old->file_lock);
        struct fdtable *src = old->fdt;
        unsigned int end = src->max_fds;
        while (end && !src->open_fds[BIT_WORD(end - 1)]) end -= BITS_PER_LONG;
        if (punch && end && punch->to >= end - 1 && punch->from < end)
            end = punch->from;
        if (end > new->fdt->max_fds) {
            spin_unlock(&old->file_lock);
            spin_lock(&new->file_lock);
            int rc = expand_files(new, end - 1);
            spin_unlock(&new->file_lock);
            if (rc < 0) {
                put_files_struct(new);
                return ERR_PTR(rc);
            }
            continue;
        }
        for (unsigned int i = 0; i < end; ++i) {
            struct file *file = src->fd[i];
            if (!file) continue;
            new->fdt->fd[i] = get_file(file);
            __set_open_fd(i, new->fdt);
            __set_close_on_exec(i, new->fdt, close_on_exec(i, old));
        }
        spin_unlock(&old->file_lock);
        return new;
    }
}

void put_files_struct(struct files_struct *files)
{
    if (!files || !atomic_dec_and_test(&files->count)) return;
    struct fdtable *fdt = files->fdt;
    for (unsigned int fd = 0; fd < fdt->max_fds; ++fd)
        if (fdt->fd[fd]) fput(fdt->fd[fd]);
    if (fdt != &files->fdtab) free_fdtable(fdt);
    kfree(files);
}

int iterate_fd(struct files_struct *files, unsigned int start,
               int (*fn)(const void *, struct file *, unsigned int), const void *data)
{
    if (!files) return 0;
    int rc = 0;
    spin_lock(&files->file_lock);
    struct fdtable *fdt = files->fdt;
    for (unsigned int i = start; i < fdt->max_fds; ++i) {
        if (fdt->fd[i] && (rc = fn(data, fdt->fd[i], i))) break;
    }
    spin_unlock(&files->file_lock);
    return rc;
}
EXPORT_SYMBOL(iterate_fd);

int syscall_unshare_task_files(struct task_struct *task)
{
    struct files_struct *files = task->files;
    if (!files || atomic_read(&files->count) == 1) return 0;
    struct files_struct *copy = dup_fd(files, NULL);
    if (IS_ERR(copy)) return PTR_ERR(copy);
    task->files = copy;
    put_files_struct(files);
    return 0;
}

void do_close_on_exec(struct files_struct *files)
{
    if (!files) return;
    for (unsigned int i = 0; i < files->fdt->max_fds; ++i) {
        if (!close_on_exec(i, files)) continue;
        struct file *file = pick_file(files, i);
        if (file) (void)close_file(sched_current_task(), file);
    }
}
/** @copydoc file_clone_open */
struct file *file_clone_open(struct file *file)
{
    struct task_file *source = task_file_from_filp(file);
    if (!source->character_file) return ERR_PTR(-EOPNOTSUPP);

    if (file_max_reached()) return ERR_PTR(-ENFILE);
    struct task_file *copy = kzalloc(sizeof(*copy), GFP_KERNEL_ACCOUNT);
    if (!copy) return ERR_PTR(-ENOMEM);
    copy->used = 1;
    atomic_long_set(&copy->filp.f_count, 1);
    copy->flags = source->flags & ~(LINUX_O_CREAT | LINUX_O_TRUNC | LINUX_O_EXCL);
    copy->kind = source->kind;
    copy->node = source->node;
    copy->landlock_denied = source->landlock_denied;
    copy->filp.f_cred = get_cred(file->f_cred);
    __builtin_memcpy(copy->path, source->path, sizeof(copy->path));
    if (source->filp.f_path.mnt)
        vfs_path_get(&source->filp.f_path, &copy->filp.f_path);
    proc_account_file(1);
    copy->proc_counted = true;
    int ret = character_file_open(new_encode_dev(file_inode(file)->i_rdev),
                                  sched_current_task(), copy, &copy->character_file);
    if (ret) {
        task_file_put(copy);
        return ERR_PTR(ret);
    }
    return &copy->filp;
}

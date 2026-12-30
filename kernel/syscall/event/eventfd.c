/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/eventfd.h>
#include <linux/export.h>
#include <linux/file.h>
#include <linux/poll.h>
#include <linux/refcount.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <reliefnt/task/types.h>
#include <reliefnt/wait.h>

/* A kernel producer owns the counter independently of the descriptor. Attach
 * only to a promoted OFD and detach before its memory can ever be reused. */
struct eventfd_ctx {
    refcount_t refs;
    spinlock_t lock;
    struct task_file *file;
    u64 detached_count;
};

void eventfd_ctx_put(struct eventfd_ctx *ctx)
{
    if (refcount_dec_and_test(&ctx->refs)) kfree(ctx);
}
EXPORT_SYMBOL(eventfd_ctx_put);

/** @brief Detach the notification target without waiting for outstanding producers. */
static int eventfd_release(struct inode *inode, struct file *filp)
{
    (void)inode;
    struct eventfd_ctx *ctx = filp->private_data;
    unsigned long flags;
    spin_lock_irqsave(&ctx->lock, flags);
    ctx->detached_count = __atomic_load_n(&ctx->file->aux, __ATOMIC_ACQUIRE);
    ctx->file = NULL;
    spin_unlock_irqrestore(&ctx->lock, flags);
    filp->private_data = NULL;
    eventfd_ctx_put(ctx);
    return 0;
}

static const struct file_operations eventfd_fops = { .release = eventfd_release };

/** @brief Acquire a counter from a pinned canonical file under descriptor ownership. */
struct eventfd_ctx *eventfd_ctx_fileget(struct file *filp)
{
    struct task_file *file = task_file_from_filp(filp);
    if (!(file->flags & TASK_FILE_FLAG_EVENTFD)) return ERR_PTR(-EINVAL);
    struct eventfd_ctx *ctx = filp->private_data;
    if (!ctx) {
        ctx = kzalloc(sizeof(*ctx), GFP_KERNEL_ACCOUNT);
        if (!ctx) return ERR_PTR(-ENOMEM);
        refcount_set(&ctx->refs, 1);
        spin_lock_init(&ctx->lock);
        ctx->file = file;
        filp->private_data = ctx;
        filp->f_op = &eventfd_fops;
    }
    refcount_inc(&ctx->refs);
    return ctx;
}
EXPORT_SYMBOL(eventfd_ctx_fileget);

struct file *eventfd_fget(int fd)
{
    struct file *file = fget(fd);
    if (!file) return ERR_PTR(-EBADF);
    if (task_file_from_filp(file)->flags & TASK_FILE_FLAG_EVENTFD) return file;
    fput(file);
    return ERR_PTR(-EINVAL);
}
EXPORT_SYMBOL(eventfd_fget);

struct eventfd_ctx *eventfd_ctx_fdget(int fd)
{
    struct file *file = eventfd_fget(fd);
    if (IS_ERR(file)) return ERR_PTR(PTR_ERR(file));
    struct eventfd_ctx *ctx = eventfd_ctx_fileget(file);
    fput(file);
    return ctx;
}
EXPORT_SYMBOL(eventfd_ctx_fdget);

/** @brief Publish one kernel event, allowing the Linux overflow sentinel.
 * Counter updates race safely with user reads and writes. The close path
 * cannot recycle the poll key until the interrupt-side notification returns.
 */
void eventfd_signal_mask(struct eventfd_ctx *ctx, __poll_t mask)
{
    unsigned long flags;
    spin_lock_irqsave(&ctx->lock, flags);
    struct task_file *file = ctx->file;
    u64 *counter = file ? &file->aux : &ctx->detached_count;
    u64 value = __atomic_load_n(counter, __ATOMIC_RELAXED);
    while (value != UINT64_MAX && !__atomic_compare_exchange_n(counter, &value,
           value + 1, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    if (file) {
        __atomic_add_fetch(&file->eventfd_read_generation, 1, __ATOMIC_RELEASE);
        kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_FILE, (uintptr_t)file,
                                            POLLIN | mask | (value >= UINT64_MAX - 1 ? POLLERR : 0));
    }
    spin_unlock_irqrestore(&ctx->lock, flags);
}
EXPORT_SYMBOL(eventfd_signal_mask);

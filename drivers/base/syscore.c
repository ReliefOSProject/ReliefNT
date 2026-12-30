/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include <linux/mutex.h>
#include <linux/syscore_ops.h>

static LIST_HEAD(syscore_ops_list);
static DEFINE_MUTEX(syscore_ops_lock);

void register_syscore_ops(struct syscore_ops *ops)
{
    mutex_lock(&syscore_ops_lock);
    list_add_tail(&ops->node, &syscore_ops_list);
    mutex_unlock(&syscore_ops_lock);
}
EXPORT_SYMBOL_GPL(register_syscore_ops);

void unregister_syscore_ops(struct syscore_ops *ops)
{
    mutex_lock(&syscore_ops_lock);
    list_del_init(&ops->node);
    mutex_unlock(&syscore_ops_lock);
}
EXPORT_SYMBOL_GPL(unregister_syscore_ops);

static void resume_from(struct list_head *node)
{
    for (; node != &syscore_ops_list; node = node->next) {
        struct syscore_ops *ops = list_entry(node, struct syscore_ops, node);
        if (ops->resume) ops->resume();
    }
}

/* Registration is quiescent during the single-CPU, IRQ-off sleep phase. */
int syscore_suspend(void)
{
    struct syscore_ops *ops;
    list_for_each_entry_reverse(ops, &syscore_ops_list, node) {
        int ret = ops->suspend ? ops->suspend() : 0;
        if (ret) {
            resume_from(ops->node.next);
            return ret;
        }
    }
    return 0;
}
EXPORT_SYMBOL_GPL(syscore_suspend);

void syscore_resume(void)
{
    resume_from(syscore_ops_list.next);
}
EXPORT_SYMBOL_GPL(syscore_resume);

void syscore_shutdown(void)
{
    struct syscore_ops *ops;
    mutex_lock(&syscore_ops_lock);
    list_for_each_entry_reverse(ops, &syscore_ops_list, node)
        if (ops->shutdown) ops->shutdown();
    mutex_unlock(&syscore_ops_lock);
}

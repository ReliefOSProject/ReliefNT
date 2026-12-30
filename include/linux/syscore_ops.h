/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SYSCORE_OPS_H
#define _LINUX_SYSCORE_OPS_H
#include <linux/list.h>

/** @brief System devices that run after regular device shutdown or suspend. */
struct syscore_ops {
    struct list_head node;
    int (*suspend)(void);
    void (*resume)(void);
    void (*shutdown)(void);
};
void register_syscore_ops(struct syscore_ops *ops);
void unregister_syscore_ops(struct syscore_ops *ops);
int syscore_suspend(void);
void syscore_resume(void);
void syscore_shutdown(void);
#endif

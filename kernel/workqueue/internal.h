/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _KERNEL_WORKQUEUE_INTERNAL_H
#define _KERNEL_WORKQUEUE_INTERNAL_H
#include <linux/types.h>
struct module;
void workqueue_cancel_module(struct module *owner);
void wake_up_worker(unsigned int cpu);
bool process_one_work(unsigned int cpu);
#endif

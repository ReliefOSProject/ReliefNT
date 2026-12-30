/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_KMSG_DUMP_H
#define _LINUX_KMSG_DUMP_H
#include <linux/list.h>

enum kmsg_dump_reason {
    KMSG_DUMP_UNDEF, KMSG_DUMP_PANIC, KMSG_DUMP_OOPS,
    KMSG_DUMP_EMERG, KMSG_DUMP_SHUTDOWN, KMSG_DUMP_MAX
};

struct kmsg_dump_detail {
    enum kmsg_dump_reason reason;
    const char *description;
};
struct kmsg_dumper {
    struct list_head list;
    void (*dump)(struct kmsg_dumper *dumper, struct kmsg_dump_detail *detail);
    enum kmsg_dump_reason max_reason;
    bool registered;
};
int kmsg_dump_register(struct kmsg_dumper *dumper);
int kmsg_dump_unregister(struct kmsg_dumper *dumper);
void kmsg_dump_desc(enum kmsg_dump_reason reason, const char *desc);
static inline void kmsg_dump(enum kmsg_dump_reason reason)
{
    kmsg_dump_desc(reason, NULL);
}
#endif

/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/proc_ns.h>
#include <linux/seq_file.h>
#include <linux/utsname.h>
#include <generated/build_info.h>
#include "../../fs/proc/internal.h"

extern initcall_t proc_version_initcall[];
const struct proc_ns_operations utsns_operations = { .name = "uts" };

static int (*version_show)(struct seq_file *, void *);
static bool fail_registration;

struct proc_dir_entry *proc_create_single_data(const char *name, umode_t mode,
                                               struct proc_dir_entry *parent,
                                               int (*show)(struct seq_file *, void *), void *data)
{
    static struct proc_dir_entry registration;
    assert(!strcmp(name, "version") && !mode && !parent && !data && show);
    if (fail_registration) return NULL;
    version_show = show;
    return &registration;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    fail_registration = true;
    assert(proc_version_initcall[0]() == -ENOMEM && !version_show);
    fail_registration = false;
    assert(!proc_version_initcall[0]() && version_show);

    char text[256], expected[256];
    int length = snprintf(expected, sizeof(expected), "%s version %s (%s)\n",
                          RELIEFOS_KERNEL_NAME, argv[1], RELIEFOS_BUILD_TIME);
    assert(length > 0 && (size_t)length < sizeof(expected));
    struct seq_file seq = { .buf = text, .size = sizeof(text) };
    assert(!version_show(&seq, NULL) && seq.count == (size_t)length);
    assert(!memcmp(text, expected, seq.count));
    assert(!strcmp(init_uts_ns.name.release, argv[1]));

    seq = (struct seq_file){ .buf = text, .size = 8 };
    assert(!version_show(&seq, NULL) && seq_has_overflowed(&seq));
    return 0;
}

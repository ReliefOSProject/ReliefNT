/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <reliefnt/version.h>

static int version_show(struct seq_file *seq, void *unused)
{
    const struct reliefos_system_info *info = reliefnt_system_info();

    (void)unused;
    seq_printf(seq, "%s version %s (%s)\n", info->kernel_name,
               info->kernel_version, info->build_time);
    return 0;
}

static int __init proc_version_init(void)
{
    return proc_create_single("version", 0, NULL, version_show) ? 0 : -ENOMEM;
}
fs_initcall(proc_version_init);

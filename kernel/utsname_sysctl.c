/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/init.h>
#include <linux/sysctl.h>
#include <linux/utsname.h>

static DEFINE_CTL_TABLE_POLL(hostname_poll);
static DEFINE_CTL_TABLE_POLL(domainname_poll);

static int proc_do_uts_string(const struct ctl_table *table, int write, void *buffer,
                              size_t *length, loff_t *pos)
{
    struct ctl_table local = *table;
    size_t offset = (char *)table->data - (char *)init_utsname();
    if (write) down_write(&uts_sem);
    else down_read(&uts_sem);
    local.data = (char *)utsname() + offset;
    int rc = proc_dostring(&local, write, buffer, length, pos);
    if (write) {
        up_write(&uts_sem);
        if (!rc) proc_sys_poll_notify(table->poll);
    } else {
        up_read(&uts_sem);
    }
    return rc;
}

#define UTS_FIELD(key, field, perm, events) {                       \
    .procname = key, .data = init_uts_ns.name.field, .mode = perm, \
    .maxlen = sizeof(init_uts_ns.name.field), .poll = events,      \
    .proc_handler = proc_do_uts_string,                             \
}

static struct ctl_table uts_kern_table[] = {
    [UTS_PROC_ARCH] = UTS_FIELD("arch", machine, 0444, NULL),
    [UTS_PROC_OSTYPE] = UTS_FIELD("ostype", sysname, 0444, NULL),
    [UTS_PROC_OSRELEASE] = UTS_FIELD("osrelease", release, 0444, NULL),
    [UTS_PROC_VERSION] = UTS_FIELD("version", version, 0444, NULL),
    [UTS_PROC_HOSTNAME] = UTS_FIELD("hostname", nodename, 0644, &hostname_poll),
    [UTS_PROC_DOMAINNAME] = UTS_FIELD("domainname", domainname, 0644, &domainname_poll),
};

/** @copydoc uts_proc_notify */
void uts_proc_notify(enum uts_proc proc)
{
    proc_sys_poll_notify(uts_kern_table[proc].poll);
}

static int __init utsname_sysctl_init(void)
{
    register_sysctl_init("kernel", uts_kern_table);
    return 0;
}
subsys_initcall(utsname_sysctl_init);

/* Test-only composition; production compiles these units independently. */
#include "../../../fs/vfs/cluster_inode.c"
#include "../../../fs/devfs/devfs.c"
#include <linux/errno.h>
#include <reliefnt/usb_printer.h>
#include "../../../fs/vfs/vfs_dir.c"
#include "../../../fs/vfs/storage_status.c"
#include "../../../fs/vfs/vfs_read.c"

int usb_printer_devfs_lookup(const char *name, struct storage_node *out)
{ (void)name; (void)out; return -ENOENT; }

int usb_printer_devfs_readdir(uint64_t *cursor, struct reliefos_dir_entry *entry)
{ (void)cursor; (void)entry; return 0; }

#include "../../../fs/vfs/cluster_times.c"

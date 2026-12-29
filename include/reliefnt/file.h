/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_FILE_H
#define RELIEFNT_FILE_H
#include <linux/errno.h>
#include <linux/file.h>
#include <reliefnt/chrdev.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/task/types.h>

/** @brief Open on a stable OFD before a driver can retain the file address.
 * @param device stat-encoded device number. @param task Opening task.
 * @param slot Unpublished descriptor. Caller discards the descriptor on failure.
 * @return Zero or negative errno. The table keeps its own reference across
 * promotion. No character registry lock spans allocation or a callback.
 */
static inline int character_file_open_fd(uint64_t device, struct task *task, struct task_file *slot)
{
    struct task_file *file = task_file_get(slot);
    if (!file)
        return -ENOMEM;
    int rc = character_file_open(device, task, file, &file->character_file);
    task_file_put(file);
    return rc;
}
#endif

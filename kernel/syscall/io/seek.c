/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/kmsg.h>

/** @brief Seek one admitted ordinary inode using its shared OFD position.
 * @param task Execution-owned caller retaining the admitted OFD until cleanup.
 * @param fd Signed low-32-bit descriptor, resolved through syscall admission.
 * @param offset Signed Linux byte offset or opaque directory position cookie.
 * @param whence Linux SEEK_SET/CUR/END/DATA/HOLE selector, low 32 bits.
 * @return New position, negative errno or internal metadata retry. Namespace
 * handles return ESPIPE for valid whence. The kmsg stream selects a record
 * cursor with zero-offset SET, END or DATA. Directories
 * preserve backend cookies without record-size conversion. Ordinary END/DATA/
 * HOLE use fresh actual-provider metadata, with the conservative permitted
 * all-data/EOF-hole interpretation. The OFD position is reserved before any
 * callback and released by common syscall cleanup; metadata wait cancellation
 * drains I/O before releasing the provider. No graph/module lock spans I/O.
 */
int64_t syscall_seek_object(struct task *task,int32_t fd,int64_t offset,uint32_t whence)
{
    struct task_file *file=task_file_for_io(task,fd);
    if(!task || !file || (file->flags&TASK_FILE_FLAG_PATH) || task->syscall_file!=file ||
       task->syscall_file_number!=LINUX_SYS_LSEEK)return -RELIEFOS_EBADF;
    if(task_device_is(file,STORAGE_DEV_KIND_KMSG)) {
        if(whence>4)return -LINUX_EINVAL;
        if(offset)return -LINUX_ESPIPE;
        switch(whence) {
        case RELIEFOS_SEEK_SET: file->aux=kmsg_first_sequence();return 0;
        case RELIEFOS_SEEK_END: file->aux=kmsg_next_sequence();return 0;
        case 3: file->aux=0;return 0; /* SEEK_DATA: no SYSLOG_ACTION_CLEAR has occurred. */
        default: return -LINUX_EINVAL;
        }
    }
    bool directory=file->node.type==RELIEFOS_FS_TYPE_DIR;
    if(!directory && file->node.type!=RELIEFOS_FS_TYPE_FILE)return -LINUX_ESPIPE;
    if(whence>4 || (directory && whence>RELIEFOS_SEEK_CUR))return -RELIEFOS_EINVAL;
    if(file->node.flags&STORAGE_NODE_FLAG_NSFS)return -LINUX_ESPIPE;
    if(file->io_owner && file->io_owner!=task->pid)return -RELIEFOS_EAGAIN;
    file->io_owner=task->pid;
    if (directory) {
        int64_t base = whence == RELIEFOS_SEEK_CUR ? file->filp.f_pos : 0;
        int64_t position;
        if (__builtin_add_overflow(base, offset, &position) || position < 0) return -EINVAL;
        file->filp.f_pos = position;
        file->read_cursor.valid = 0;
        file->aux = 0;
        return position;
    }
    task_regular_file_init(file);
    if (!(file->filp.f_mode & FMODE_LSEEK) || !file->filp.f_op || !file->filp.f_op->llseek)
        return -ESPIPE;
    if (whence >= RELIEFOS_SEEK_END) {
        task->regular_io.active = true;
        storage_set_io_async_context(false);
    }
    loff_t result = file->filp.f_op->llseek(&file->filp, offset, whence);
    if (result != -RELIEFOS_EAGAIN && result != KERNEL_SYSCALL_BLOCKED)
        task->regular_io.active = false;
    return result;
}

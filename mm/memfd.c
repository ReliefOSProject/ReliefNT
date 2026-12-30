/* SPDX-License-Identifier: Apache-2.0 */
#include "../kernel/syscall/internal.h"
#include <linux/memfd.h>
#include <reliefnt/swap.h>

/**
 * @brief Create an anonymous shared file while preserving resource failure errors.
 * @param name_ptr User address of a diagnostic name, empty or at most 249 bytes.
 * @param flags Supported MFD creation flags.
 * @return A new descriptor or negative validation, descriptor or backing-store errno.
 * Failed attachment or sizing releases the unpublished descriptor under execution ownership.
 */
int64_t syscall_memfd_create(uint64_t name_ptr, uint32_t flags)
{
    struct task_struct *task = sched_current_task();
    struct task_file *file;
    char name[250];
    int fd;
    int ret;
    if (!task ||
        (flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING)))
        return -RELIEFOS_EINVAL;
#ifdef CONFIG_SWAP
    if(task->lookup_scope.armed) {
        struct task_user_text text={0};
        ret=task_lookup_user_text(task,name_ptr,sizeof(name),false,&text);
        if(!ret) {
            size_t i=0;do{name[i]=text.text[i];}while(name[i++] && i<sizeof(name));
        }
    } else
#endif
        ret = copy_user_path(name, sizeof(name), name_ptr);
    if (ret) return ret == -RELIEFOS_ENAMETOOLONG ? -RELIEFOS_EINVAL : ret;
    size_t length = 0;
    while (name[length]) ++length;
    fd = task_allocate_fd(task, 0, &file);
    if (fd < 0) return fd;
    file->flags = RELIEFOS_O_RDWR;
    ret = task_shm_attach(file, flags);
    if (ret < 0) {
        task_discard_file_fd(task, fd);
        return ret;
    }
    ret = task_shm_truncate(file, 0);
    if (ret < 0) {
        task_discard_file_fd(task, fd);
        return ret;
    }
    if (flags & MFD_CLOEXEC) task_fd_set_descriptor_flags(task, fd, RELIEFOS_FD_CLOEXEC);
    ret=task_shm_set_name(file,name,length);
    if(ret){task_discard_file_fd(task,fd);return ret;}
    return fd;
}

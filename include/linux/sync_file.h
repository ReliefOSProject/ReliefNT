/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SYNC_FILE_H
#define _LINUX_SYNC_FILE_H
#include <linux/dma-fence.h>
#include <linux/file.h>
#include <linux/wait.h>
#include <uapi/linux/sync_file.h>

struct sync_file {
    struct file *file;
    char user_name[32];
    struct list_head sync_file_list;
    wait_queue_head_t wq;
    unsigned long flags;
    struct dma_fence *fence;
    struct dma_fence_cb cb;
};
enum { POLL_ENABLED };
struct sync_file *sync_file_create(struct dma_fence *fence);
struct dma_fence *sync_file_get_fence(int fd);
char *sync_file_get_name(struct sync_file *sync_file, char *buf, int len);
#endif

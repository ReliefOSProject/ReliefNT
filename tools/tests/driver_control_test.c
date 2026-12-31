/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <reliefnt/module.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>

static struct task_struct calling_task;
static unsigned int copies, calls, allocations;
static unsigned char image[64];
static unsigned char parameters[4096] __attribute__((aligned(4096))) = "debug=1";

struct task_struct *sched_current_task(void) { return &calling_task; }
void *kernel_malloc(size_t size)
{
    void *ptr = malloc(size);
    if (ptr)
        ++allocations;
    return ptr;
}
void kernel_free(void *ptr)
{
    if (ptr) {
        assert(allocations);
        --allocations;
        free(ptr);
    }
}

int user_copy_from_task(struct task_struct *task, void *out, uint64_t address, uint64_t length)
{
    assert(task == &calling_task);
    ++copies;
    if (address != (uintptr_t)image && address != (uintptr_t)parameters)
        return -EFAULT;
    assert(length <= (address == (uintptr_t)image ? sizeof(image) : sizeof(parameters)));
    memcpy(out, (const void *)(uintptr_t)address, length);
    return 0;
}

int module_load_image(const void *data, size_t size, const char *args, unsigned int flags)
{
    assert(data != image && size == sizeof(image) && !memcmp(data, image, size));
    assert(!strcmp(args, "debug=1") && !flags);
    ++calls;
    return -ENOEXEC;
}

struct task_file *task_file_for_io(struct task_struct *task, int fd)
{ (void)task; (void)fd; abort(); }
struct task_file *task_file_get(struct task_file *file) { (void)file; abort(); }
void task_file_put(struct task_file *file) { (void)file; abort(); }
int module_file_validate(const struct task_file *file, unsigned int flags)
{ (void)file; (void)flags; abort(); }
int module_load_file(struct task_file *file, const char *args, unsigned int flags)
{ (void)file; (void)args; (void)flags; abort(); }
int module_unload(const char *name, unsigned int flags) { (void)name; (void)flags; abort(); }

int main(void)
{
    const uint64_t data = (uintptr_t)image, args = (uintptr_t)parameters;
    assert(syscall_modules(LINUX_SYS_INIT_MODULE, data, sizeof(image), args) == -EPERM);
    assert(!copies && !calls && !allocations);
    calling_task.cap_effective = 1ULL << CAP_SYS_MODULE;
    assert(syscall_modules(LINUX_SYS_INIT_MODULE, data, 63, args) == -ENOEXEC);
    assert(!copies && !calls && !allocations);
    assert(syscall_modules(LINUX_SYS_INIT_MODULE, 0, sizeof(image), args) == -EFAULT);
    assert(copies == 1 && !calls && !allocations);
    assert(syscall_modules(LINUX_SYS_INIT_MODULE, data, sizeof(image), 0) == -EFAULT);
    assert(copies == 2 && !calls && !allocations);
    assert(syscall_modules(LINUX_SYS_INIT_MODULE, data, sizeof(image), args) == -ENOEXEC);
    assert(copies == 4 && calls == 1 && !allocations);
    puts("Linux init_module permission, usercopy, rejection and cleanup passed");
}

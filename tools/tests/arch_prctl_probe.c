/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static const uint64_t parent_word = UINT64_C(0x982da5c6e1f47350);
static const uint64_t worker_word = UINT64_C(0x68c31e50b2d94fa7);

/** @brief Read real segment-relative data, not only the kernel's saved value. */
static uint64_t read_gs_word(void)
{
    uint64_t value;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(value) : : "memory");
    return value;
}

/** @brief Read the executing thread's GS base through the Linux x86-64 ABI. */
static uintptr_t get_gs(void)
{
    uintptr_t base = UINTPTR_MAX;
    assert(syscall(SYS_arch_prctl, ARCH_GET_GS, &base) == 0);
    return base;
}

/** @brief Verify independent GS state after CLONE_SETTLS and rescheduling. */
static void *worker(void *unused)
{
    (void)unused;
    assert(read_gs_word() == parent_word);
    assert(syscall(SYS_arch_prctl, ARCH_SET_GS, &worker_word) == 0);
    for (unsigned i = 0; i < 64; ++i) {
        assert(sched_yield() == 0);
        assert(read_gs_word() == worker_word);
    }
    assert(get_gs() == (uintptr_t)&worker_word);
    return NULL;
}

int main(int argc, char **argv)
{
    assert(get_gs() == 0); /* Also checked immediately after exec. */
    if (argc > 1)
        return 0;

    assert(syscall(SYS_arch_prctl, ARCH_SET_GS, &parent_word) == 0);
    assert(get_gs() == (uintptr_t)&parent_word && read_gs_word() == parent_word);
    errno = 0;
    assert(syscall(SYS_arch_prctl, ARCH_SET_GS, UINTPTR_MAX) == -1 && errno == EPERM);
    errno = 0;
    assert(syscall(SYS_arch_prctl, ARCH_GET_GS, NULL) == -1 && errno == EFAULT);
    assert(read_gs_word() == parent_word);

    pthread_t thread;
    assert(pthread_create(&thread, NULL, worker, NULL) == 0);
    for (unsigned i = 0; i < 64; ++i) {
        assert(sched_yield() == 0);
        assert(read_gs_word() == parent_word);
    }
    assert(pthread_join(thread, NULL) == 0 && get_gs() == (uintptr_t)&parent_word);

    /* A userspace selector load must survive a context switch too, even
     * without the FSGSBASE instructions. Use this ABI's own data selector. */
    uint16_t selector, actual;
    __asm__ volatile("mov %%ss, %0; mov %0, %%gs" : "=&r"(selector) : : "memory");
    assert(sched_yield() == 0);
    __asm__ volatile("mov %%gs, %0" : "=r"(actual));
    assert(actual == selector && get_gs() == 0);
    assert(syscall(SYS_arch_prctl, ARCH_SET_GS, &parent_word) == 0);

    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        assert(read_gs_word() == parent_word);
        char *const args[] = {argv[0], "exec", NULL};
        execv(argv[0], args);
        _exit(111);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(syscall(SYS_arch_prctl, ARCH_SET_GS, 0UL) == 0 && get_gs() == 0);
    puts("PASS arch_prctl: GS access, errors, thread isolation, selector, fork and exec");
    return 0;
}

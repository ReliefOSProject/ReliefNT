/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <assert.h>
#include <cpuid.h>
#include <elf.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

static const uint64_t original_sse = UINT64_C(0x0102030405060708);
static const uint64_t replacement_sse = UINT64_C(0x1122334455667788);

static void tracee(int input)
{
    char ready;
    assert(read(input, &ready, 1) == 1);
    uint64_t result;
    __asm__ volatile("movq %1, %%xmm0; int3; movq %%xmm0, %0"
                     : "=r"(result) : "r"(original_sse) : "xmm0", "memory");
    _exit(result == replacement_sse ? 0 : 1);
}

int main(void)
{
    int gate[2];
    assert(pipe(gate) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(gate[1]);
        tracee(gate[0]);
    }
    close(gate[0]);
    assert(ptrace(PTRACE_SEIZE, child, 0, 0) == 0);
    assert(write(gate[1], "x", 1) == 1);
    close(gate[1]);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP);

    struct user_fpregs_struct fpregs;
    assert(ptrace(PTRACE_GETFPREGS, child, 0, &fpregs) == 0);
    uint64_t sse;
    memcpy(&sse, fpregs.xmm_space, sizeof(sse));
    assert(sse == original_sse);
    memcpy(fpregs.xmm_space, &replacement_sse, sizeof(replacement_sse));
    assert(ptrace(PTRACE_SETFPREGS, child, 0, &fpregs) == 0);

    struct user_fpregs_struct snapshot;
    struct iovec iov = {.iov_base = &snapshot, .iov_len = sizeof(snapshot)};
    assert(ptrace(PTRACE_GETREGSET, child, NT_PRFPREG, &iov) == 0 && iov.iov_len == sizeof(snapshot));
    memcpy(&sse, snapshot.xmm_space, sizeof(sse));
    assert(sse == replacement_sse);
    snapshot.mxcsr |= 0x80000000u;
    assert(ptrace(PTRACE_SETREGSET, child, NT_PRFPREG, &iov) == -1 && errno == EINVAL);

    static uint8_t xstate[65536];
    iov = (struct iovec){.iov_base = xstate, .iov_len = sizeof(xstate)};
    unsigned eax, ebx, ecx, edx;
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) && (ecx & bit_OSXSAVE)) {
        assert(ptrace(PTRACE_GETREGSET, child, NT_X86_XSTATE, &iov) == 0 && iov.iov_len >= 576);
        uint64_t features;
        memcpy(&features, xstate + 464, sizeof(features));
        assert((features & 3) == 3);
        if (__builtin_cpu_supports("avx")) assert((features & 4) && iov.iov_len >= 832);
        assert(ptrace(PTRACE_SETREGSET, child, NT_X86_XSTATE, &iov) == 0);
        dprintf(STDOUT_FILENO, "XSAVE regset length %zu, features %#llx\n", iov.iov_len,
                (unsigned long long)features);
    }

    assert(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    dprintf(STDOUT_FILENO, "PASS Linux ptrace floating-point regsets\n");
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return 0;
}

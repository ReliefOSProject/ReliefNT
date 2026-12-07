/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile uint64_t watched;

__attribute__((noinline)) static void write_watched(void)
{
    watched = 42;
}

static void debug_write(pid_t child, unsigned reg, uintptr_t value)
{
    size_t offset = offsetof(struct user, u_debugreg[0]) + reg * sizeof(long);
    assert(ptrace(PTRACE_POKEUSER, child, offset, value) == 0);
}

static void expect_breakpoint(pid_t child, unsigned slot)
{
    int status;
    assert(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP);
    siginfo_t info;
    assert(ptrace(PTRACE_GETSIGINFO, child, 0, &info) == 0);
    assert(info.si_signo == SIGTRAP && info.si_code == TRAP_HWBKPT);
    errno = 0;
    long dr6 = ptrace(PTRACE_PEEKUSER, child, offsetof(struct user, u_debugreg[6]), 0);
    assert(!errno && (dr6 & (1L << slot)));
}

int main(void)
{
    int gate[2];
    assert(pipe(gate) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(gate[1]);
        char ready;
        assert(read(gate[0], &ready, 1) == 1);
        write_watched();
        _exit(watched == 42 ? 0 : 1);
    }
    close(gate[0]);
    assert(ptrace(PTRACE_SEIZE, child, 0, 0) == 0);
    assert(ptrace(PTRACE_INTERRUPT, child, 0, 0) == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFSTOPPED(status) &&
           (status >> 16) == PTRACE_EVENT_STOP);

    debug_write(child, 0, (uintptr_t)write_watched);
    debug_write(child, 7, 1);
    assert(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    assert(write(gate[1], "x", 1) == 1);
    close(gate[1]);
    expect_breakpoint(child, 0);
    struct user_regs_struct regs;
    assert(ptrace(PTRACE_GETREGS, child, 0, &regs) == 0 && regs.rip == (uintptr_t)write_watched);

    debug_write(child, 1, (uintptr_t)&watched);
    debug_write(child, 7, (9ul << 20) | (1ul << 2));
    assert(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    expect_breakpoint(child, 1);
    debug_write(child, 7, 0);
    assert(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    dprintf(STDOUT_FILENO, "PASS Linux ptrace instruction breakpoints and data watchpoints\n");
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return 0;
}

/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

static void wait_exit(pid_t task, unsigned code)
{
    int status;
    for (;;) {
        assert(waitpid(task, &status, 0) == task);
        if (WIFEXITED(status)) break;
        assert(WIFSTOPPED(status) && WSTOPSIG(status) == SIGCHLD);
        assert(ptrace(PTRACE_CONT, task, 0, 0) == 0);
    }
    assert((unsigned)WEXITSTATUS(status) == code);
}

static void wait_event(pid_t task, unsigned event, int signal)
{
    int status;
    assert(waitpid(task, &status, 0) == task);
    assert(WIFSTOPPED(status) && WSTOPSIG(status) == signal && (unsigned)status >> 16 == event);
    if (event) {
        siginfo_t info;
        assert(ptrace(PTRACE_GETSIGINFO, task, 0, &info) == 0);
        assert(info.si_code == (int)((event << 8) | SIGTRAP));
    }
}

static unsigned long event_message(pid_t task)
{
    unsigned long message;
    assert(ptrace(PTRACE_GETEVENTMSG, task, 0, &message) == 0);
    return message;
}

static void *thread_exit(void *argument)
{
    return argument;
}

static int process_exit(void *argument)
{
    (void)argument;
    return 23;
}

static void create_child(unsigned event, int gate)
{
    char byte;
    assert(read(gate, &byte, 1) == 1);
    if (event == PTRACE_EVENT_CLONE) {
        pthread_t thread;
        assert(pthread_create(&thread, NULL, thread_exit, NULL) == 0);
        assert(pthread_join(thread, NULL) == 0);
        assert(read(gate, &byte, 1) == 1);
    } else {
        static unsigned char stack[64 * 1024] __attribute__((aligned(16)));
        pid_t child;
        if (event == PTRACE_EVENT_VFORK) child = vfork();
        else if (event == PTRACE_EVENT_FORK) child = fork();
        else child = clone(process_exit, stack + sizeof(stack), CLONE_UNTRACED | SIGCHLD, NULL);
        assert(child >= 0);
        if (!child) _exit(23);
        wait_exit(child, 23);
    }
    _exit(0);
}

static void check_fork_event(unsigned event)
{
    int gate[2];
    assert(pipe(gate) == 0);
    pid_t tracee = fork();
    assert(tracee >= 0);
    if (!tracee) {
        close(gate[1]);
        create_child(event, gate[0]);
    }
    close(gate[0]);
    unsigned long options = PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEFORK |
        PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE | PTRACE_O_TRACEVFORKDONE;
    assert(ptrace(PTRACE_SEIZE, tracee, 0, options) == 0);
    assert(write(gate[1], "x", 1) == 1);
    if (event) {
        wait_event(tracee, event, SIGTRAP);
        pid_t child = (pid_t)event_message(tracee);
        assert(child > 0 && child != tracee);
        wait_event(child, PTRACE_EVENT_STOP, SIGTRAP);
        assert(ptrace(PTRACE_CONT, child, 0, 0) == 0);
        if (event == PTRACE_EVENT_VFORK) {
            wait_exit(child, 23);
            assert(ptrace(PTRACE_CONT, tracee, 0, 0) == 0);
            wait_event(tracee, PTRACE_EVENT_VFORK_DONE, SIGTRAP);
            assert(event_message(tracee) == (unsigned long)child);
        }
        if (event == PTRACE_EVENT_FORK || event == PTRACE_EVENT_VFORK) {
            assert(ptrace(PTRACE_SYSCALL, tracee, 0, 0) == 0);
            wait_event(tracee, 0, SIGTRAP | 0x80);
            struct user_regs_struct regs;
            assert(ptrace(PTRACE_GETREGS, tracee, 0, &regs) == 0);
            assert(regs.rax == (unsigned long)child);
        }
        assert(ptrace(PTRACE_CONT, tracee, 0, 0) == 0);
        if (event != PTRACE_EVENT_VFORK) wait_exit(child, event == PTRACE_EVENT_FORK ? 23 : 0);
        if (event == PTRACE_EVENT_CLONE) assert(write(gate[1], "y", 1) == 1);
    }
    close(gate[1]);
    wait_exit(tracee, 0);
}

int main(void)
{
    check_fork_event(PTRACE_EVENT_FORK);
    check_fork_event(PTRACE_EVENT_VFORK);
    check_fork_event(PTRACE_EVENT_CLONE);
    check_fork_event(0);
    dprintf(STDOUT_FILENO, "PASS Linux ptrace fork, vfork, vfork-done and clone events\n");
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return 0;
}

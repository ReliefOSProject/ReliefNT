/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

static void fail(const char *expression, int line)
{
    dprintf(STDERR_FILENO, "FAIL ptrace-exitkill line=%d errno=%d %s\n",
            line, errno, expression);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    exit(1);
}

#define CHECK(expression) do { if (!(expression)) fail(#expression, __LINE__); } while (0)

enum exitkill_case { RUNNING, STOPPED, CLEARED, DETACHED };

struct trace_request {
    pid_t child;
    enum exitkill_case mode;
    int ready[2], finish[2];
};

static void *tracer_thread(void *argument)
{
    const struct trace_request *request = argument;
    pid_t child = request->child;
    unsigned long options = request->mode == STOPPED ? 0 : PTRACE_O_EXITKILL;
    CHECK(ptrace(PTRACE_SEIZE, child, 0, options) == 0);
    if (request->mode != RUNNING) {
        CHECK(ptrace(PTRACE_INTERRUPT, child, 0, 0) == 0);
        int status;
        CHECK(waitpid(child, &status, __WNOTHREAD) == child);
        CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP &&
              status >> 16 == PTRACE_EVENT_STOP);
        if (request->mode == STOPPED)
            CHECK(ptrace(PTRACE_SETOPTIONS, child, 0, PTRACE_O_EXITKILL) == 0);
        if (request->mode == CLEARED)
            CHECK(ptrace(PTRACE_SETOPTIONS, child, 0, 0) == 0);
        if (request->mode == DETACHED)
            CHECK(ptrace(PTRACE_DETACH, child, 0, 0) == 0);
    }
    CHECK(write(request->ready[1], "r", 1) == 1);
    char byte;
    CHECK(read(request->finish[0], &byte, 1) == 1);
    return NULL;
}

static void check_exitkill(enum exitkill_case mode)
{
    int enter[2], entered[2];
    CHECK(pipe(enter) == 0 && pipe(entered) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(enter[1]);
        close(entered[0]);
        char byte;
        if (write(entered[1], "r", 1) != 1) _exit(101);
        if (mode == RUNNING) for (;;) __asm__ volatile("pause");
        _exit(read(enter[0], &byte, 1) == 1 ? 23 : 102);
    }
    close(enter[0]);
    close(entered[1]);
    char byte;
    CHECK(read(entered[0], &byte, 1) == 1);
    close(entered[0]);

    struct trace_request request = {.child = child, .mode = mode};
    CHECK(pipe(request.ready) == 0 && pipe(request.finish) == 0);
    pthread_t tracer;
    CHECK(pthread_create(&tracer, NULL, tracer_thread, &request) == 0);
    CHECK(read(request.ready[0], &byte, 1) == 1);
    if (mode == STOPPED || mode == CLEARED) {
        struct user_regs_struct regs;
        errno = 0;
        CHECK(ptrace(PTRACE_GETREGS, child, 0, &regs) == -1 && errno == ESRCH);
        CHECK(kill(child, SIGCONT) == 0);
    }
    CHECK(write(request.finish[1], "x", 1) == 1);
    CHECK(pthread_join(tracer, NULL) == 0);
    close(request.ready[0]);
    close(request.ready[1]);
    close(request.finish[0]);
    close(request.finish[1]);

    bool killed = mode == RUNNING || mode == STOPPED;
    if (!killed) CHECK(write(enter[1], "x", 1) == 1);
    close(enter[1]);
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    if (killed) CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    else CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 23);
    dprintf(STDOUT_FILENO, "PASS ptrace-exitkill case=%d\n", mode);
}

int main(void)
{
    check_exitkill(RUNNING);
    check_exitkill(STOPPED);
    check_exitkill(CLEARED);
    check_exitkill(DETACHED);
    dprintf(STDOUT_FILENO, "PASS ptrace-exitkill completed\n");
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return 0;
}

/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile unsigned long marker = 0x123456789abcdef0UL;
static const char *program_path;

static void fail(const char *expression, int line)
{
    dprintf(STDERR_FILENO, "FAIL ptrace-exit line=%d errno=%d %s\n", line, errno, expression);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    exit(1);
}

#define CHECK(expression) do { if (!(expression)) fail(#expression, __LINE__); } while (0)

static void final_status(pid_t child, int expected)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    if (status != expected)
        dprintf(STDERR_FILENO, "ptrace-exit child=%ld status=%#x expected=%#x\n",
                (long)child, status, expected);
    CHECK(status == expected);
}

static unsigned long exit_event(pid_t child)
{
    siginfo_t info;
    CHECK(waitid(P_PID, child, &info, WEXITED | WSTOPPED | WNOWAIT) == 0);
    CHECK(info.si_pid == child && info.si_code == CLD_TRAPPED &&
          info.si_status == ((PTRACE_EVENT_EXIT << 8) | SIGTRAP));
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP &&
          status >> 16 == PTRACE_EVENT_EXIT);
    unsigned long message;
    CHECK(ptrace(PTRACE_GETEVENTMSG, child, 0, &message) == 0);
    CHECK(ptrace(PTRACE_GETSIGINFO, child, 0, &info) == 0);
    CHECK(info.si_signo == SIGTRAP && info.si_code == ((PTRACE_EVENT_EXIT << 8) | SIGTRAP));
    struct user_regs_struct regs;
    CHECK(ptrace(PTRACE_GETREGS, child, 0, &regs) == 0);
    CHECK(regs.rip && regs.rsp);
    errno = 0;
    CHECK((unsigned long)ptrace(PTRACE_PEEKDATA, child, &marker, 0) == marker && errno == 0);
    CHECK(ptrace(PTRACE_POKEDATA, child, &marker, 0x76543210UL) == 0);
    CHECK(ptrace(PTRACE_PEEKDATA, child, &marker, 0) == 0x76543210L);
    CHECK(kill(child, 0) == 0);
    CHECK(waitpid(child, &status, WNOHANG) == 0);
    return message;
}

enum exit_mode { CONTINUE, DETACH, SYSCALL, SINGLESTEP, KILL_STOPPED, SIGNAL_EXIT, KILL_EXIT };

static void check_exit(enum exit_mode mode)
{
    int gate[2];
    CHECK(pipe(gate) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(gate[1]);
        char byte;
        if (read(gate[0], &byte, 1) != 1) _exit(100);
        syscall(SYS_exit, 23);
        _exit(101);
    }
    close(gate[0]);
    CHECK(ptrace(PTRACE_SEIZE, child, 0, PTRACE_O_TRACEEXIT) == 0);
    int expected = 23 << 8;
    if (mode == SIGNAL_EXIT || mode == KILL_EXIT) {
        int signal = mode == KILL_EXIT ? SIGKILL : SIGTERM;
        CHECK(kill(child, signal) == 0);
        expected = signal;
        if (mode == SIGNAL_EXIT) {
            int status;
            CHECK(waitpid(child, &status, 0) == child);
            CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == SIGTERM && status >> 16 == 0);
            CHECK(ptrace(PTRACE_CONT, child, 0, SIGTERM) == 0);
        }
    } else CHECK(write(gate[1], "x", 1) == 1);
    close(gate[1]);
    CHECK(exit_event(child) == (unsigned)expected);
    if (mode == KILL_STOPPED) {
        CHECK(kill(child, SIGKILL) == 0);
        /* Some Linux versions finish this exit only after the exit stop is
         * explicitly resumed. ESRCH is also valid if SIGKILL already won. */
        errno = 0;
        long resumed = ptrace(PTRACE_CONT, child, 0, 0);
        CHECK(resumed == 0 || (resumed == -1 && errno == ESRCH));
    } else {
        enum __ptrace_request request = PTRACE_CONT;
        if (mode == DETACH) request = PTRACE_DETACH;
        if (mode == SYSCALL) request = PTRACE_SYSCALL;
        if (mode == SINGLESTEP) request = PTRACE_SINGLESTEP;
        CHECK(ptrace(request, child, 0, SIGUSR1) == 0);
    }
    final_status(child, expected);
    dprintf(STDOUT_FILENO, "PASS ptrace-exit mode=%d\n", mode);
}

struct tracer_request { pid_t child; bool exitkill; int gate; };

static void *departing_tracer(void *argument)
{
    const struct tracer_request *request = argument;
    unsigned long options = PTRACE_O_TRACEEXIT | (request->exitkill ? PTRACE_O_EXITKILL : 0);
    CHECK(ptrace(PTRACE_SEIZE, request->child, 0, options) == 0);
    CHECK(write(request->gate, "x", 1) == 1);
    CHECK(exit_event(request->child) == (23u << 8));
    return NULL;
}

static void check_tracer_death(bool exitkill)
{
    int gate[2];
    CHECK(pipe(gate) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(gate[1]);
        char byte;
        _exit(read(gate[0], &byte, 1) == 1 ? 23 : 100);
    }
    close(gate[0]);
    struct tracer_request request = {.child = child, .exitkill = exitkill, .gate = gate[1]};
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, departing_tracer, &request) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
    close(gate[1]);
    final_status(child, 23 << 8);
    dprintf(STDOUT_FILENO, "PASS ptrace-exit tracer-death exitkill=%d\n", exitkill);
}

static volatile sig_atomic_t delivered_signal;
static volatile sig_atomic_t delivered_code;
static volatile sig_atomic_t delivered_pid;
static volatile sig_atomic_t delivered_value;

static void signal_handler(int number, siginfo_t *info, void *context)
{
    (void)context;
    delivered_signal = number;
    delivered_code = info->si_code;
    delivered_pid = info->si_pid;
    delivered_value = info->si_value.sival_int;
}

static void check_signal_delivery(unsigned mode)
{
    int gate[2], ready[2];
    CHECK(pipe(gate) == 0 && pipe(ready) == 0);
    pid_t sender = getpid();
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(gate[1]);
        close(ready[0]);
        struct sigaction action = {.sa_sigaction = signal_handler, .sa_flags = SA_SIGINFO};
        CHECK(sigaction(SIGUSR1, &action, NULL) == 0);
        if (mode == 5) action.sa_handler = SIG_IGN;
        CHECK(sigaction(SIGUSR2, &action, NULL) == 0);
        CHECK(write(ready[1], "r", 1) == 1);
        char byte;
        ssize_t result;
        do result = read(gate[0], &byte, 1); while (result == -1 && errno == EINTR);
        CHECK(result == 1);
        int expected = mode == 1 || mode == 3 || mode == 5 ? 0 :
            mode == 2 ? SIGUSR2 : SIGUSR1;
        CHECK(delivered_signal == expected);
        if (expected) {
            CHECK(delivered_pid == sender);
            CHECK(delivered_code == (mode == 2 ? SI_USER : SI_QUEUE));
            if (mode != 2) CHECK(delivered_value == 0x1234);
        }
        syscall(SYS_exit, 23);
        _exit(105);
    }
    close(gate[0]);
    close(ready[1]);
    char byte;
    CHECK(read(ready[0], &byte, 1) == 1);
    close(ready[0]);
    CHECK(ptrace(PTRACE_SEIZE, child, 0, PTRACE_O_TRACEEXIT) == 0);
    int number = mode == 5 ? SIGUSR2 : SIGUSR1;
    CHECK(sigqueue(child, number, (union sigval){.sival_int = 0x1234}) == 0);
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == number && status >> 16 == 0);
    siginfo_t info;
    CHECK(ptrace(PTRACE_GETSIGINFO, child, 0, &info) == 0);
    CHECK(info.si_signo == number && info.si_code == SI_QUEUE && info.si_pid == sender &&
          info.si_value.sival_int == 0x1234);
    enum __ptrace_request request = mode == 3 || mode == 4 ? PTRACE_DETACH : PTRACE_CONT;
    int injected = mode == 1 || mode == 3 ? 0 : mode == 2 ? SIGUSR2 : number;
    CHECK(ptrace(request, child, 0, injected) == 0);
    CHECK(write(gate[1], "x", 1) == 1);
    close(gate[1]);
    if (request != PTRACE_DETACH) {
        CHECK(exit_event(child) == (23u << 8));
        CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    }
    final_status(child, 23 << 8);
    dprintf(STDOUT_FILENO, "PASS ptrace-exit signal-delivery mode=%u\n", mode);
}

struct group_request { int gate; bool exec; };

static void *group_worker(void *argument)
{
    const struct group_request *request = argument;
    char byte;
    CHECK(read(request->gate, &byte, 1) == 1);
    if (request->exec) {
        char *args[] = {(char *)program_path, "--exec-child", NULL};
        execv(args[0], args);
        _exit(104);
    }
    for (;;) __asm__ volatile("pause");
    return NULL;
}

static void check_group_exit(int exec_thread)
{
    int gate[2], ready[2];
    CHECK(pipe(gate) == 0 && pipe(ready) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(gate[1]);
        close(ready[0]);
        char byte;
        CHECK(read(gate[0], &byte, 1) == 1);
        struct group_request request = {.gate = gate[0], .exec = exec_thread == 2};
        pthread_t worker;
        CHECK(pthread_create(&worker, NULL, group_worker, &request) == 0);
        CHECK(write(ready[1], "r", 1) == 1);
        CHECK(read(gate[0], &byte, 1) == 1);
        if (exec_thread == 2) for (;;) pause();
        if (exec_thread == 1) {
            char *args[] = {(char *)program_path, "--exec-child", NULL};
            execv(args[0], args);
            _exit(103);
        }
        _exit(37);
    }
    close(gate[0]);
    close(ready[1]);
    CHECK(ptrace(PTRACE_SEIZE, child, 0,
                 PTRACE_O_TRACEEXIT | PTRACE_O_TRACECLONE | PTRACE_O_TRACEEXEC) == 0);
    CHECK(write(gate[1], "x", 1) == 1);
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFSTOPPED(status) && status >> 16 == PTRACE_EVENT_CLONE);
    unsigned long message;
    CHECK(ptrace(PTRACE_GETEVENTMSG, child, 0, &message) == 0);
    pid_t worker = (pid_t)message;
    CHECK(waitpid(worker, &status, 0) == worker);
    CHECK(WIFSTOPPED(status) && status >> 16 == PTRACE_EVENT_STOP);
    CHECK(ptrace(PTRACE_CONT, worker, 0, 0) == 0);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    char byte;
    CHECK(read(ready[0], &byte, 1) == 1);
    close(ready[0]);
    CHECK(write(gate[1], "xy", 2) == 2);
    close(gate[1]);
    bool leader_done = false, worker_done = false, exec_seen = false;
    unsigned leader_stops = 0, worker_stops = 0;
    while (!leader_done || (!worker_done && exec_thread != 2)) {
        pid_t stopped = waitpid(-1, &status, __WALL);
        CHECK(stopped == child || stopped == worker);
        if (!WIFSTOPPED(status)) {
            CHECK(WIFEXITED(status));
            CHECK(WEXITSTATUS(status) == (exec_thread ? 0 : 37));
            if (stopped == child) leader_done = true;
            else worker_done = true;
            continue;
        }
        unsigned event = (unsigned)status >> 16;
        if (event == PTRACE_EVENT_EXIT) {
            CHECK(ptrace(PTRACE_GETEVENTMSG, stopped, 0, &message) == 0);
            CHECK(message == (unsigned)(exec_thread ? 0 : 37 << 8));
            if (stopped == child) ++leader_stops;
            else ++worker_stops;
        } else {
            CHECK(exec_thread && stopped == child && event == PTRACE_EVENT_EXEC && !exec_seen);
            CHECK(ptrace(PTRACE_GETEVENTMSG, stopped, 0, &message) == 0);
            CHECK(message == (unsigned long)(exec_thread == 2 ? worker : child));
            exec_seen = true;
        }
        CHECK(ptrace(PTRACE_CONT, stopped, 0, 0) == 0);
    }
    CHECK(leader_stops == (exec_thread == 2 ? 2u : 1u));
    CHECK(worker_stops == (exec_thread == 2 ? 0u : 1u));
    CHECK(exec_seen == (exec_thread != 0));
    if (exec_thread == 2) {
        errno = 0;
        CHECK(waitpid(worker, &status, __WALL | WNOHANG) == -1 && errno == ECHILD);
        errno = 0;
        CHECK(kill(worker, 0) == -1 && errno == ESRCH);
    }
    dprintf(STDOUT_FILENO, "PASS ptrace-exit group-exit exec=%d\n", exec_thread);
}

static void check_namespace_exec(void)
{
    pid_t coordinator = fork();
    CHECK(coordinator >= 0);
    if (!coordinator) {
        CHECK(unshare(CLONE_NEWPID) == 0);
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            CHECK(getpid() == 1);
            check_group_exit(2);
            _exit(0);
        }
        final_status(child, 0);
        _exit(0);
    }
    final_status(coordinator, 0);
    dprintf(STDOUT_FILENO, "PASS ptrace-exit namespace-exec\n");
}

static void check_core_exit(void)
{
    int directory = open(".", O_RDONLY | O_DIRECTORY);
    CHECK(directory >= 0);
    CHECK(mkdir("/tmp", 01777) == 0 || errno == EEXIST);
    char path[] = "/tmp/ptrace-exit-XXXXXX";
    CHECK(mkdtemp(path) != NULL && chdir(path) == 0);
    int gate[2];
    CHECK(pipe(gate) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(gate[1]);
        struct rlimit limit = {32 * 1024 * 1024, 32 * 1024 * 1024};
        CHECK(setrlimit(RLIMIT_CORE, &limit) == 0);
        char byte;
        CHECK(read(gate[0], &byte, 1) == 1);
        raise(SIGSEGV);
        _exit(106);
    }
    close(gate[0]);
    CHECK(ptrace(PTRACE_SEIZE, child, 0, PTRACE_O_TRACEEXIT) == 0);
    CHECK(write(gate[1], "x", 1) == 1);
    close(gate[1]);
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == SIGSEGV && status >> 16 == 0);
    CHECK(ptrace(PTRACE_CONT, child, 0, SIGSEGV) == 0);
    CHECK(exit_event(child) == (SIGSEGV | 0x80u));
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    final_status(child, SIGSEGV | 0x80);
    int core = open("core", O_RDONLY);
    CHECK(core >= 0);
    unsigned char magic[4];
    CHECK(read(core, magic, sizeof(magic)) == sizeof(magic));
    CHECK(magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F');
    close(core);
    CHECK(unlink("core") == 0 && fchdir(directory) == 0 && rmdir(path) == 0);
    close(directory);
    dprintf(STDOUT_FILENO, "PASS ptrace-exit core-status\n");
}

static void check_vfork_exit(bool seize)
{
    int gate[2];
    CHECK(pipe(gate) == 0);
    pid_t parent = fork();
    CHECK(parent >= 0);
    if (!parent) {
        close(gate[1]);
        char byte;
        CHECK(read(gate[0], &byte, 1) == 1);
        if (!seize) {
            CHECK(ptrace(PTRACE_TRACEME, 0, 0, 0) == 0);
            raise(SIGSTOP);
        }
        pid_t child = vfork();
        if (!child) _exit(29);
        CHECK(child > 0);
        final_status(child, 29 << 8);
        _exit(23);
    }
    close(gate[0]);
    unsigned long options = PTRACE_O_TRACEEXIT | PTRACE_O_TRACEVFORK | PTRACE_O_TRACEVFORKDONE;
    if (seize) CHECK(ptrace(PTRACE_SEIZE, parent, 0, options) == 0);
    CHECK(write(gate[1], "x", 1) == 1);
    close(gate[1]);
    int status;
    if (!seize) {
        CHECK(waitpid(parent, &status, 0) == parent);
        CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
        CHECK(ptrace(PTRACE_SETOPTIONS, parent, 0, options) == 0);
        CHECK(ptrace(PTRACE_CONT, parent, 0, 0) == 0);
    }
    CHECK(waitpid(parent, &status, 0) == parent);
    CHECK(WIFSTOPPED(status) && status >> 16 == PTRACE_EVENT_VFORK);
    unsigned long message;
    CHECK(ptrace(PTRACE_GETEVENTMSG, parent, 0, &message) == 0);
    pid_t child = (pid_t)message;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == (seize ? SIGTRAP : SIGSTOP));
    CHECK(status >> 16 == (seize ? PTRACE_EVENT_STOP : 0));
    CHECK(ptrace(PTRACE_CONT, parent, 0, 0) == 0);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    CHECK(exit_event(child) == (29u << 8));
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    final_status(child, 29 << 8);
    CHECK(waitpid(parent, &status, 0) == parent);
    CHECK(WIFSTOPPED(status) && status >> 16 == PTRACE_EVENT_VFORK_DONE);
    CHECK(ptrace(PTRACE_GETEVENTMSG, parent, 0, &message) == 0 && message == (unsigned long)child);
    CHECK(ptrace(PTRACE_CONT, parent, 0, 0) == 0);
    CHECK(waitpid(parent, &status, 0) == parent);
    if (WIFSTOPPED(status) && WSTOPSIG(status) == SIGCHLD && status >> 16 == 0) {
        CHECK(ptrace(PTRACE_CONT, parent, 0, 0) == 0);
        CHECK(waitpid(parent, &status, 0) == parent);
    }
    CHECK(WIFSTOPPED(status) && status >> 16 == PTRACE_EVENT_EXIT);
    CHECK(ptrace(PTRACE_GETEVENTMSG, parent, 0, &message) == 0 && message == (23u << 8));
    CHECK(ptrace(PTRACE_CONT, parent, 0, 0) == 0);
    final_status(parent, 23 << 8);
    dprintf(STDOUT_FILENO, "PASS ptrace-exit vfork seize=%d\n", seize);
}

int main(int argc, char **argv)
{
    program_path = argv[0];
    if (argc > 1) return 0;
    struct rlimit limit = {.rlim_cur = 0, .rlim_max = RLIM_INFINITY};
    CHECK(setrlimit(RLIMIT_CORE, &limit) == 0);
    if (getpid() == 1) {
        CHECK(mkdir("/proc", 0555) == 0 || errno == EEXIST);
        CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0 || errno == EBUSY);
        int pattern = open("/proc/sys/kernel/core_pattern", O_WRONLY);
        if (pattern >= 0) {
            CHECK(write(pattern, "core\n", 5) == 5);
            close(pattern);
        }
    }
    for (enum exit_mode mode = CONTINUE; mode <= KILL_EXIT; ++mode) check_exit(mode);
    check_tracer_death(false);
    check_tracer_death(true);
    for (unsigned mode = 0; mode < 6; ++mode) check_signal_delivery(mode);
    check_group_exit(0);
    check_group_exit(1);
    check_group_exit(2);
    check_namespace_exec();
    check_core_exit();
    check_vfork_exit(false);
    check_vfork_exit(true);
    dprintf(STDOUT_FILENO, "PASS ptrace-exit completed\n");
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return 0;
}

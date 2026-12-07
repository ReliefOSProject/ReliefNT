/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void check_clean_timers(int id)
{
    struct itimerspec value;
    assert(syscall(SYS_timer_gettime, id, &value) == -1 && errno == EINVAL);
}

static void check_allocation(const char *program)
{
    struct rlimit before, limit;
    assert(getrlimit(RLIMIT_SIGPENDING, &before) == 0);
    limit = before;
    limit.rlim_cur = 48;
    assert(setrlimit(RLIMIT_SIGPENDING, &limit) == 0);

    struct sigevent event = {.sigev_notify = SIGEV_NONE};
    int ids[48], count = 0;
    while (count < 48 && !syscall(SYS_timer_create, CLOCK_MONOTONIC, &event, &ids[count]))
        ++count;
    assert(count > 32);
    int spare;
    assert(syscall(SYS_timer_create, CLOCK_MONOTONIC, &event, &spare) == -1 && errno == EAGAIN);
    assert(syscall(SYS_timer_delete, ids[--count]) == 0);
    assert(syscall(SYS_timer_create, CLOCK_MONOTONIC, &event, &spare) == 0);

    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        check_clean_timers(ids[0]);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    while (count) assert(syscall(SYS_timer_delete, ids[--count]) == 0);
    assert(syscall(SYS_timer_delete, spare) == 0);
    assert(setrlimit(RLIMIT_SIGPENDING, &before) == 0);

    child = fork();
    assert(child >= 0);
    if (!child) {
        assert(syscall(SYS_timer_create, CLOCK_MONOTONIC, &event, &spare) == 0);
        char id[24];
        snprintf(id, sizeof(id), "%d", spare);
        execl(program, program, id, NULL);
        abort();
    }
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static siginfo_t wait_signal(int signal)
{
    sigset_t mask;
    siginfo_t info;
    struct timespec limit = {.tv_sec = 2};
    sigemptyset(&mask);
    sigaddset(&mask, signal);
    assert(sigtimedwait(&mask, &info, &limit) == signal);
    return info;
}

static void check_wall_timers(void)
{
    int id;
    const struct itimerspec period = {.it_value.tv_nsec = 10000000,
                                     .it_interval.tv_nsec = 10000000};
    assert(syscall(SYS_timer_create, CLOCK_MONOTONIC, NULL, &id) == 0);
    assert(syscall(SYS_timer_settime, id, 0, &period, NULL) == 0);
    assert(nanosleep(&(struct timespec){.tv_nsec = 150000000}, NULL) == 0);
    siginfo_t info = wait_signal(SIGALRM);
    assert(info.si_code == SI_TIMER && info.si_timerid == id && info.si_value.sival_int == id);
    assert(info.si_overrun >= 3 && syscall(SYS_timer_getoverrun, id) == info.si_overrun);
    assert(syscall(SYS_timer_delete, id) == 0);

    struct sigevent event = {.sigev_notify = SIGEV_THREAD_ID, .sigev_signo = SIGUSR1,
                             .sigev_value.sival_int = 73};
    event._sigev_un._tid = (int)syscall(SYS_gettid);
    assert(syscall(SYS_timer_create, CLOCK_MONOTONIC, &event, &id) == 0);
    /* An absolute timestamp in the past must expire promptly. */
    assert(syscall(SYS_timer_settime, id, TIMER_ABSTIME,
                   &(struct itimerspec){.it_value.tv_nsec = 1}, NULL) == 0);
    info = wait_signal(SIGUSR1);
    assert(info.si_code == SI_TIMER && info.si_value.sival_int == 73);
    assert(syscall(SYS_timer_delete, id) == 0);
}

static uint64_t clock_ns(clockid_t clock)
{
    struct timespec now;
    assert(clock_gettime(clock, &now) == 0);
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static void check_cpu_timer(clockid_t clock, int signal)
{
    struct sigevent event = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = signal};
    int id;
    assert(syscall(SYS_timer_create, clock, &event, &id) == 0);
    assert(syscall(SYS_timer_settime, id, 0,
                   &(struct itimerspec){.it_value.tv_nsec = 40000000}, NULL) == 0);
    assert(nanosleep(&(struct timespec){.tv_nsec = 100000000}, NULL) == 0);
    sigset_t pending;
    assert(sigpending(&pending) == 0 && !sigismember(&pending, signal));
    uint64_t start = clock_ns(clock);
    while (clock_ns(clock) - start < 60000000) {}
    siginfo_t info = wait_signal(signal);
    assert(info.si_code == SI_TIMER && info.si_timerid == id);
    assert(syscall(SYS_timer_delete, id) == 0);
}

static void check_cpu_interval(int timer, int signal)
{
    struct itimerval value = {.it_value.tv_usec = 40000, .it_interval.tv_usec = 50000};
    assert(setitimer(timer, &value, NULL) == 0);
    assert(nanosleep(&(struct timespec){.tv_nsec = 100000000}, NULL) == 0);
    sigset_t pending;
    assert(sigpending(&pending) == 0 && !sigismember(&pending, signal));
    assert(getitimer(timer, &value) == 0 && value.it_interval.tv_usec == 50000 &&
           value.it_value.tv_usec > 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(getitimer(timer, &value) == 0 && value.it_value.tv_sec == 0 &&
               value.it_value.tv_usec == 0 && value.it_interval.tv_usec == 0);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    uint64_t start = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    while (clock_ns(CLOCK_PROCESS_CPUTIME_ID) - start < 170000000) {
        for (volatile unsigned i = 0; i < 10000; ++i) {}
    }
    siginfo_t info = wait_signal(signal);
    assert(info.si_code == SI_KERNEL);
    assert(setitimer(timer, &(struct itimerval){.it_interval.tv_usec = 20000}, &value) == 0);
    assert(value.it_interval.tv_usec == 50000);
    assert(getitimer(timer, &value) == 0 && value.it_value.tv_usec == 0 &&
           value.it_interval.tv_usec == 20000);
}

static void check_interval_exec(const char *program)
{
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        struct itimerval value = {.it_value.tv_sec = 4, .it_interval.tv_usec = 50000};
        assert(setitimer(ITIMER_VIRTUAL, &value, NULL) == 0);
        assert(setitimer(ITIMER_PROF, &value, NULL) == 0);
        execl(program, program, "interval", NULL);
        abort();
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void probe(const char *program)
{
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGALRM);
    sigaddset(&blocked, SIGUSR1);
    sigaddset(&blocked, SIGUSR2);
    sigaddset(&blocked, SIGVTALRM);
    sigaddset(&blocked, SIGPROF);
    assert(sigprocmask(SIG_BLOCK, &blocked, NULL) == 0);
    check_allocation(program);
    check_wall_timers();
    check_cpu_timer(CLOCK_PROCESS_CPUTIME_ID, SIGUSR2);
    check_cpu_timer(CLOCK_THREAD_CPUTIME_ID, SIGUSR2);
    clockid_t encoded;
    assert(clock_getcpuclockid(0, &encoded) == 0);
    check_cpu_timer(encoded, SIGUSR2);
    puts("PASS native POSIX timer allocation, signal metadata, fork/exec and CPU clocks");
    check_cpu_interval(ITIMER_VIRTUAL, SIGVTALRM);
    check_cpu_interval(ITIMER_PROF, SIGPROF);
    check_interval_exec(program);
    puts("PASS virtual and profiling interval timers, signal metadata, fork and exec");
}

int main(int argc, char **argv)
{
    if (argc == 2) {
        if (!strcmp(argv[1], "interval")) {
            struct itimerval value;
            assert(getitimer(ITIMER_VIRTUAL, &value) == 0 && value.it_value.tv_sec > 0 &&
                   value.it_interval.tv_usec == 50000);
            assert(getitimer(ITIMER_PROF, &value) == 0 && value.it_value.tv_sec > 0 &&
                   value.it_interval.tv_usec == 50000);
        } else {
            check_clean_timers(atoi(argv[1]));
        }
        return 0;
    }
    if (getpid() != 1) {
        probe(argv[0]);
        return 0;
    }
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        probe(argv[0]);
        fflush(stdout);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    reboot(RB_POWER_OFF);
    for (;;) pause();
}

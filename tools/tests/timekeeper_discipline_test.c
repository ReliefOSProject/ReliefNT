#include <reliefnt/console.h>
#include <assert.h>
#include <stdio.h>
#include "../../kernel/time/time.c"

/** @brief Supply scheduler-owned CPU times and check timekeeper lock ordering. */
int sched_cpu_clock_get(int32_t clock, bool resolution, struct linux_timespec *value)
{
    assert(!raw_spin_is_locked(&clock_lock));
    if (clock != LINUX_CLOCK_PROCESS_CPUTIME_ID &&
        clock != LINUX_CLOCK_THREAD_CPUTIME_ID)
        return -LINUX_EINVAL;
    if (value) {
        value->tv_sec = resolution ? 0 : 2;
        value->tv_nsec = resolution ? 10000000 : 30000000;
    }
    return 0;
}
void hrtimer_run_queues(void) { assert(!raw_spin_is_locked(&clock_lock)); }
void run_local_timers(void) { assert(!raw_spin_is_locked(&clock_lock)); }
void sched_on_tick(void) { assert(!raw_spin_is_locked(&clock_lock)); }
void kthread_tick(void) { assert(!raw_spin_is_locked(&clock_lock)); }
void kernel_poll_readiness_notify(void) { assert(!raw_spin_is_locked(&clock_lock)); }
/* This existing test covers the PIT discipline; the dedicated vDSO fixture
 * exercises trusted TSC interpolation with a controlled counter. */
u64 clocksource_read_ns(void) { return 0; }
uint32_t smp_cpu_count(void) { return 2; }
bool smp_cpu_online(uint32_t cpu) { return cpu < 2; }
void console_printf(const char *format, ...) { (void)format; }

void console_log(enum console_log_level level, const char *format, ...)
{
    (void)level; (void)format;
}
int main(void)
{
    struct linux_timespec cpu;
    assert(time_clock_get(LINUX_CLOCK_THREAD_CPUTIME_ID, &cpu) == 0);
    assert(cpu.tv_sec == 2 && cpu.tv_nsec == 30000000);
    assert(time_clock_get(LINUX_CLOCK_PROCESS_CPUTIME_ID, &cpu) == 0);
    assert(time_clock_getres(LINUX_CLOCK_THREAD_CPUTIME_ID, &cpu) == 0);
    assert(cpu.tv_sec == 0 && cpu.tv_nsec == 10000000);
    assert(time_clock_getres(LINUX_CLOCK_PROCESS_CPUTIME_ID, NULL) == 0);
    wall_clock_valid=1;
    wall_unix_seconds=1700000000;
    struct linux_timex tx={.modes=ADJ_FREQUENCY,.freq=32768000};
    assert(time_adjust(&tx,true)==TIME_ERROR);
    for(unsigned i=0;i<100;i++) time_on_tick();
    struct linux_timespec wall, mono, raw;
    assert(time_clock_get(LINUX_CLOCK_REALTIME,&wall)==0);
    assert(time_clock_get(LINUX_CLOCK_MONOTONIC,&mono)==0);
    assert(time_clock_get(LINUX_CLOCK_MONOTONIC_RAW,&raw)==0);
    assert(wall.tv_sec==1700000001 && wall.tv_nsec==500000);
    assert(mono.tv_sec==1 && mono.tv_nsec==500000);
    assert(raw.tv_sec==1 && raw.tv_nsec==0);
    assert(time_set_wall_clock_ns(1700000100,999999999)==0);
    assert(time_clock_get(LINUX_CLOCK_MONOTONIC,&raw)==0);
    assert(raw.tv_sec==mono.tv_sec && raw.tv_nsec==mono.tv_nsec);
    time_on_tick();
    assert(time_clock_get(LINUX_CLOCK_REALTIME,&wall)==0);
    assert(wall.tv_sec==1700000101 && wall.tv_nsec==10004999);
    assert(time_set_wall_clock_ns(1700000100,1000000000)==-1);
    assert(!raw_spin_is_locked(&clock_lock) && !preempt_count());
    puts("PASS real timekeeper: disciplined realtime/monotonic, unchanged RAW, atomic steps and lock boundaries");
}

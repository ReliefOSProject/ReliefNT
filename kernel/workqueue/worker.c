/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/workqueue.h>
#include <linux/kthread.h>
#include <reliefnt/console.h>
#include <reliefnt/kernel.h>
#include <reliefnt/kthread.h>
#include <reliefnt/smp.h>
#include "internal.h"

static struct task_struct *workers[NR_CPUS];
static unsigned int worker_count, next_worker;
static bool worker_busy[NR_CPUS];

static int worker_thread(void *context)
{
    unsigned int cpu = (uintptr_t)context;
    while (!kthread_should_stop()) {
        __atomic_store_n(&worker_busy[cpu], true, __ATOMIC_RELEASE);
        unsigned int done = 0;
        while (done < 8 && process_one_work(cpu)) ++done;
        __atomic_store_n(&worker_busy[cpu], false, __ATOMIC_RELEASE);
        if (done == 8) kthread_yield();
        else kthread_sleep_until(UINT64_MAX);
    }
    return 0;
}

void wake_up_worker(unsigned int cpu)
{
    unsigned int count = __atomic_load_n(&worker_count, __ATOMIC_ACQUIRE);
    if (!count) return;
    if (cpu < count) {
        wake_up_process(workers[cpu]);
        return;
    }
    unsigned int start = __atomic_fetch_add(&next_worker, 1, __ATOMIC_RELAXED);
    for (unsigned int i = 0; i < count; ++i) {
        unsigned int n = (start + i) % count;
        if (!__atomic_load_n(&worker_busy[n], __ATOMIC_ACQUIRE) && smp_cpu_online(n)) {
            wake_up_process(workers[n]);
            return;
        }
    }
    wake_up_process(workers[start % count]);
}

/** @brief Bring the boot workqueues online before user scheduling begins. */
void workqueue_init(void)
{
    if (worker_count) return;
    unsigned int count = smp_cpu_count();
    if (count > NR_CPUS) count = NR_CPUS;
    for (unsigned int cpu = 0; cpu < count; ++cpu) {
        workers[cpu] = kthread_create_on_cpu(worker_thread, (void *)(uintptr_t)cpu, cpu, "kworker/%u:0");
        if (IS_ERR(workers[cpu])) {
            console_fatal("[workqueue] worker creation failed on CPU %u (%ld)\n",
                          cpu, PTR_ERR(workers[cpu]));
            kernel_idle_loop();
        }
    }
    __atomic_store_n(&worker_count, count, __ATOMIC_RELEASE);
    for (unsigned int cpu = 0; cpu < count; ++cpu) wake_up_worker(cpu);
}

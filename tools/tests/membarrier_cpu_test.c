#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>
#include <reliefnt/smp.h>
#include <reliefnt/lock.h>
#include <reliefnt/paging.h>

static _Thread_local uint32_t test_cpu;
static atomic_int stop_workers;
static atomic_uint sent[4];
static atomic_uint tlb_flushes[4];
static atomic_uint_fast64_t cr3_command[3];
static atomic_uint cr3_stage[3];
static atomic_bool cr3_continue[3];
static _Thread_local bool cr3_wait;
enum { CR3_WAITING = 1, CR3_COMPLETE = 2 };
void x86_64_flush_user_tlb(void)
{
    atomic_fetch_add(&tlb_flushes[test_cpu], 1);
}

static _Thread_local uint64_t irq_state = 1ULL << 9;
static _Thread_local unsigned irq_saves;
static atomic_uint producers_ready[201];

/** @brief Model a serializing CR3 load, optionally pausing at the hardware boundary. */
void x86_64_load_cr3(uint64_t root)
{
    assert(root && !(root & 0xfff) && irq_state == 0);
    if (!cr3_wait) return;
    atomic_store(&cr3_stage[test_cpu], CR3_WAITING);
    while (!atomic_load(&cr3_continue[test_cpu])) smp_membarrier_poll();
}
uint32_t smp_current_cpu(void) { return test_cpu; }
uint32_t smp_cpu_count(void) { return 4; }
bool smp_cpu_online(uint32_t cpu) { return cpu < 3; }
const struct smp_cpu_info *smp_cpu_info(uint32_t cpu)
{
    static const struct smp_cpu_info topology[4]={{.apic_id=0},{.apic_id=1},{.apic_id=2},{.apic_id=3}};
    assert(cpu < 4);return topology+cpu;
}
uint64_t kernel_irq_save(void) { ++irq_saves;uint64_t flags=irq_state;irq_state=0;return flags; }
void kernel_irq_restore(uint64_t flags) { irq_state=flags; }
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock,uint64_t *flags)
{
    *flags=kernel_irq_save();
    while(__atomic_exchange_n(&lock->state,1,__ATOMIC_ACQUIRE))smp_membarrier_poll();
}
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock,uint64_t flags)
{
    __atomic_store_n(&lock->state,0,__ATOMIC_RELEASE);kernel_irq_restore(flags);
}

void apic_send_ipi(uint32_t destination, uint8_t vector)
{
    assert(vector == SMP_MEMBARRIER_VECTOR && destination < 3 && destination != test_cpu);
    atomic_fetch_add_explicit(&sent[destination], 1, memory_order_relaxed);
}

static void *remote_cpu(void *argument)
{
    test_cpu = (uintptr_t)argument;
    while (!atomic_load_explicit(&stop_workers, memory_order_relaxed)) {
        /* Model the lock-free handler also used with masked interrupts. */
        smp_membarrier_poll();
        if (!atomic_load_explicit(&cr3_command[test_cpu], memory_order_relaxed)) continue;
        uint64_t command = atomic_exchange(&cr3_command[test_cpu], 0);
        if (!command) continue;
        cr3_wait = command & 1;
        uint64_t flags = kernel_irq_save();
        paging_load_cr3(command & ~1ULL);
        kernel_irq_restore(flags);
        atomic_store(&cr3_stage[test_cpu], CR3_COMPLETE);
    }
    return NULL;
}

/** @brief Exercise parallel publishers with masked interrupts and exact effects. */
static void *concurrent_cpu(void *argument)
{
    test_cpu = (uintptr_t)argument;
    irq_state = 0; /* No asynchronous IPI handler can make progress here. */
    for (unsigned i = 0; i < 200; ++i) {
        atomic_fetch_add(&producers_ready[i], 1);
        while (atomic_load(&producers_ready[i]) < 3) smp_membarrier_poll();
        if (i & 1) smp_flush_user_tlb();
        else smp_membarrier(true);
        assert(irq_state == 0);
    }
    atomic_fetch_add(&producers_ready[200], 1);
    while (atomic_load(&producers_ready[200]) < 3) smp_membarrier_poll();
    return NULL;
}

/** @brief Start a remote CR3 load and wait for it to pause or finish. */
static void change_remote_root(unsigned cpu, uint64_t root, bool pause)
{
    atomic_store(&cr3_continue[cpu], false);
    atomic_store(&cr3_stage[cpu], 0);
    atomic_store(&cr3_command[cpu], root | (pause ? 1 : 0));
    unsigned expected = pause ? CR3_WAITING : CR3_COMPLETE;
    while (atomic_load(&cr3_stage[cpu]) != expected) smp_membarrier_poll();
}

/** @brief Resume a hardware load and wait until the new root is published. */
static void finish_remote_load(unsigned cpu)
{
    atomic_store(&cr3_continue[cpu], true);
    while (atomic_load(&cr3_stage[cpu]) != CR3_COMPLETE) smp_membarrier_poll();
}

/** @brief Confirm the scoped request reaches only potential users and waits for them. */
static void expect_root_flush(uint64_t root, bool cpu1, bool cpu2)
{
    unsigned before[2], completed[2];
    for (unsigned cpu = 1; cpu < 3; ++cpu) {
        before[cpu - 1] = atomic_load(sent + cpu);
        completed[cpu - 1] = atomic_load(tlb_flushes + cpu);
    }
    smp_flush_tlb_for_root(root);
    const bool affected[] = {cpu1, cpu2};
    for (unsigned cpu = 1; cpu < 3; ++cpu) {
        /* A sent-but-not-acknowledged invalidation is insufficient to reuse a frame. */
        assert(atomic_load(sent + cpu) == before[cpu - 1] + affected[cpu - 1]);
        assert(atomic_load(tlb_flushes + cpu) == completed[cpu - 1] + affected[cpu - 1]);
    }
    assert(irq_state == (1ULL << 9) && !atomic_load(sent + 3));
}

/** @brief Check matching, unrelated, unknown, entering and leaving roots. */
static void test_scoped_tlb(void)
{
    const uint64_t root = 0x1000, other = 0x2000;
    pthread_t workers[2];
    atomic_store(&stop_workers, 0);
    for (uintptr_t cpu = 1; cpu < 3; ++cpu)
        assert(!pthread_create(workers + cpu - 1, NULL, remote_cpu, (void *)cpu));
    change_remote_root(1, root, false);
    expect_root_flush(root, true, true); /* CPU 2 has not reported a root yet. */
    change_remote_root(2, other, false);
    expect_root_flush(root, true, false);
    change_remote_root(2, root, true);
    expect_root_flush(root, true, true);
    finish_remote_load(2);
    expect_root_flush(root, true, true);
    change_remote_root(2, other, true);
    expect_root_flush(root, true, true);
    finish_remote_load(2);
    change_remote_root(1, other, false);
    expect_root_flush(root, false, false);
    atomic_store(&stop_workers, 1);
    for (unsigned i = 0; i < 2; ++i) assert(!pthread_join(workers[i], NULL));
    puts("PASS root-scoped TLB rendezvous with shared, unrelated and switching CR3s");
}

int main(void)
{
    alarm(10);
    smp_membarrier_poll();
    assert(irq_saves == 0 && irq_state == (1ULL << 9));
    pthread_t workers[2];
    for (uintptr_t i = 1; i <= 2; ++i) assert(pthread_create(&workers[i - 1], NULL, remote_cpu, (void *)i) == 0);
    for (uint64_t sequence = 1; sequence <= 2000; ++sequence) {
        if (sequence % 3 == 0) smp_flush_user_tlb();
        else smp_membarrier(sequence % 2);
        assert(atomic_load(&sent[0]) == 0 && atomic_load(&sent[3]) == 0);
        assert(irq_state == (1ULL << 9));

    }
    atomic_store(&stop_workers, 1);
    for (unsigned i = 0; i < 2; ++i) {
        assert(pthread_join(workers[i], NULL) == 0);
        assert(atomic_load(&sent[i + 1]) == 2000);
        assert(atomic_load(&tlb_flushes[i + 1]) == 2000 / 3);
    }
    unsigned sent_before[3];
    for (unsigned cpu = 0; cpu < 3; ++cpu) sent_before[cpu] = atomic_load(sent + cpu);
    unsigned flushed_before[3];
    for (unsigned cpu = 0; cpu < 3; ++cpu)
        flushed_before[cpu] = atomic_load(&tlb_flushes[cpu]);
    pthread_t producers[3];
    for (uintptr_t cpu = 0; cpu < 3; ++cpu)
        assert(pthread_create(&producers[cpu], NULL, concurrent_cpu, (void *)cpu) == 0);
    for (unsigned cpu = 0; cpu < 3; ++cpu) assert(pthread_join(producers[cpu], NULL) == 0);
    for (unsigned cpu = 0; cpu < 3; ++cpu)
        assert(atomic_load(sent + cpu) == sent_before[cpu] + 400);
    for (unsigned cpu = 0; cpu < 3; ++cpu)
        /* 100 local TLB barriers flush before/after, 200 remote ones once. */
        assert(atomic_load(&tlb_flushes[cpu]) == flushed_before[cpu] + 400);
    unsigned saves = irq_saves;
    smp_membarrier_poll();
    assert(irq_saves == saves);
    test_scoped_tlb();
    alarm(0);
    puts("PASS concurrent membarrier/TLB rendezvous with masked IRQs and preserved flags");
    puts("PASS membarrier CPU rendezvous: remote acknowledgement, offline CPUs, repeated normal/sync-core barriers");
}

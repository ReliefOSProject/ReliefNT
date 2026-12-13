/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <reliefnt/arch.h>
#include <reliefnt/mm.h>
#include <reliefnt/smp.h>
#include <reliefnt/vdso_data.h>

/* Byte layout of the 32-byte KVM MSR record, independent of the reader. */
struct clock_record {
    uint32_t version, pad;
    uint64_t tsc, ns;
    uint32_t multiplier;
    int8_t shift;
    uint8_t flags, tail[2];
};
_Static_assert(sizeof(struct clock_record) == 32, "KVM clock test fixture size");

static const uint64_t gpa = 0x1000;
static unsigned char *records[5];
static unsigned writes, cpu_queries, cycle_reads;
static uint32_t cpu;
static bool hypervisor, kvm, update_on_tsc;
static uint32_t features;
static uint64_t cycles;

static void publish(struct clock_record record)
{
    assert(records[cpu]);
    memcpy(records[cpu], &record, sizeof(record));
}

void kvm_clock_cpuid(uint32_t leaf, uint32_t out[4])
{
    memset(out, 0, 4 * sizeof(*out));
    switch (leaf) {
    case 1:
        out[2] = hypervisor ? 0x80000000u : 0;
        out[3] = 0x10u;
        break;
    case 0x40000000u:
        out[0] = 0x40000001u;
        if (kvm) memcpy(out + 1, "KVMKVMKVM\0\0", 12);
        break;
    case 0x40000001u:
        out[0] = features;
        break;
    default:
        assert(0);
    }
}

uint64_t mm_virt_to_phys(const void *address)
{
    assert(cpu < sizeof(records)/sizeof(*records));
    assert((uintptr_t)address % 64 == 0);
    records[cpu] = (unsigned char *)(uintptr_t)address;
    return gpa + 64u * cpu;
}

void kvm_clock_write_msr(uint32_t index, uint64_t value)
{
    assert(index == 0x4b564d01u);
    assert(value == (gpa + 64u * cpu) + 1);
    ++writes;
}

uint32_t smp_current_cpu(void)
{
    ++cpu_queries;
    return cpu;
}

uint64_t kvm_clock_cycles(void)
{
    ++cycle_reads;
    if (update_on_tsc) {
        update_on_tsc = false;
        publish((struct clock_record){.version = 4, .tsc = 4000, .ns = 9000,
            .multiplier = 0x80000000u, .shift = 1, .flags = 1});
    }
    return cycles;
}

int main(void)
{
    uint64_t us = 77;
    arch_sched_clock_init_cpu(cpu, NULL); /* Bare hardware. */
    hypervisor = true;
    arch_sched_clock_init_cpu(cpu, NULL); /* Non-KVM hypervisor. */
    kvm = true;
    features = 0x8;
    arch_sched_clock_init_cpu(cpu, NULL); /* No cross-CPU stability feature. */
    assert(writes == 0 && !records[cpu]);
    assert(!arch_sched_clock_us(&us) && us == 77 && cpu_queries == 0);

    features = 0x1000008;
    _Alignas(64) struct reliefnt_pvclock_time shared = {0};
    arch_sched_clock_init_cpu(cpu, &shared);
    arch_sched_clock_init_cpu(cpu, NULL);
    assert(writes == 1 && records[cpu] == (unsigned char *)&shared);
    cycles = 6000;
    struct clock_record value = {.version = 2, .tsc = 1000, .ns = 7000,
        .multiplier = 0x80000000u, .shift = 1, .flags = 1};
    publish(value);
    assert(arch_sched_clock_us(&us) && us == 12);

    cpu = 1;
    assert(!arch_sched_clock_us(&us) && us == 12); /* AP not registered yet. */
    arch_sched_clock_init_cpu(cpu, NULL);
    assert(writes == 2 && records[1] != records[0]);
    publish((struct clock_record){.version = 2, .tsc = 2000, .ns = 12000,
        .multiplier = 0x80000000u, .shift = -1, .flags = 1});
    assert(arch_sched_clock_us(&us) && us == 13);

    cpu = 0;
    unsigned reads = cycle_reads;
    value.version = 3;
    publish(value);
    assert(!arch_sched_clock_us(&us) && us == 13 && cycle_reads == reads);
    value.version = 2;
    value.flags = 0;
    publish(value);
    assert(!arch_sched_clock_us(&us) && us == 13);
    value.flags = 1;
    publish(value);
    update_on_tsc = true;
    assert(arch_sched_clock_us(&us) && us == 11); /* Use only the new even snapshot. */
    cycles = 3999;
    assert(!arch_sched_clock_us(&us) && us == 11);
    value.shift = -64;
    publish(value);
    assert(!arch_sched_clock_us(&us) && us == 11);
    value.shift = 1;
    value.ns = UINT64_MAX;
    publish(value);
    assert(!arch_sched_clock_us(&us) && us == 11);
    puts("PASS KVM scheduler clock: registration, CPU-local data, conversion, sequence retry and fallback");
    return 0;
}

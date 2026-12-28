/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <reliefnt/kmsg.h>
#include <reliefnt/mm.h>
#include <reliefnt/time.h>
#include <linux/printk.h>
#include <linux/time.h>
#include "../../fs/pstore/internal.h"

#define PHYSICAL 0x4000000u
#define RECORD_SIZE 4096u
#define PAYLOAD_SIZE (RECORD_SIZE - 12u)

static _Alignas(4096) unsigned char retained[8][RECORD_SIZE];

void *mm_phys_to_virt(uint64_t physical)
{
    return physical >= PHYSICAL && physical < PHYSICAL + sizeof(retained) ?
        (unsigned char *)retained + (physical - PHYSICAL) : NULL;
}

int printk(const char *format, ...)
{
    (void)format;
    return 0;
}

void time_panic_realtime(struct linux_timespec *value)
{
    *value = (struct linux_timespec){0};
}

size_t printk_panic_snapshot(char *buffer, size_t capacity)
{
    (void)buffer;
    (void)capacity;
    return 0;
}

/** @brief Seed a Linux-format buffer using little-endian x86 fields. */
static void seed(unsigned index, uint32_t start, uint32_t size, const char *data)
{
    const uint32_t fields[] = {0x43474244, start, size};
    memcpy(retained[index], fields, sizeof(fields));
    uint32_t first = start < size ? start : 0;
    for (size_t i = 0; data[i]; ++i)
        retained[index][sizeof(fields) + (first + i) % PAYLOAD_SIZE] = (unsigned char)data[i];
}

int main(void)
{
    struct ramoops_config cfg;
    pstore_configure("quiet ramoops.mem_address=0x4000000 ramoops.mem_size=32768", &cfg);
    assert(cfg.memory.start == PHYSICAL && cfg.memory.bytes == sizeof(retained));
    assert(cfg.record_size == RECORD_SIZE);
    struct ramoops_config rejected;
    pstore_configure("ramoops.mem_size=32768 ramoops.mem_address=0xfffffffffffff000", &rejected);
    assert(!rejected.memory.bytes);
    pstore_configure("ramoops.mem_size=32768 ramoops.mem_address=0x4000000 ramoops.ecc=16", &rejected);
    assert(!rejected.memory.bytes);
    pstore_configure("ramoops.mem_size=32768 ramoops.mem_address=0x4000001", &rejected);
    assert(!rejected.memory.bytes);

    const char plain[] = "====1700000000.123456-D\nPanic#1 Part1\n";
    seed(0, sizeof(plain) - 1u, sizeof(plain) - 1u, plain);
    const char compressed[] = "====1700000001.000000-C\nCompressed";
    seed(1, PAYLOAD_SIZE - 5u, PAYLOAD_SIZE, compressed);
    retained[2][0] = 1;
    seed(3, 100, PAYLOAD_SIZE + 1u, plain);
    seed(4, 100, 99, plain);
    seed(5, 32, 32, "====1700000000.1234567-D\nInvalid");
    seed(6, 28, 28, "====1700000000.000000-X\nBad");
    seed(7, 8, 8, "====0.0\n");
    cfg.memory.accepted = true;
    pstore_init(&cfg);
    assert(ramoops_count == 8);
    for (unsigned i = 2; i < ramoops_count; ++i)
        assert(ramoops_records[i].state == RAMOOPS_EMPTY);
    assert(ramoops_records[0].state == RAMOOPS_PRESENT && !ramoops_records[0].compressed);
    assert(ramoops_records[0].seconds == 1700000000 && ramoops_records[0].microseconds == 123456);
    assert(ramoops_records[0].length == sizeof("Panic#1 Part1\n") - 1u);
    assert(ramoops_records[1].state == RAMOOPS_PRESENT && ramoops_records[1].compressed);
    char bytes[PAYLOAD_SIZE];
    ramoops_read(0, 8, bytes, 6);
    assert(!memcmp(bytes, "Part1\n", 6));
    uint32_t count = ramoops_records[1].length;
    ramoops_read(1, 0, bytes, count);
    assert(!memcmp(bytes, "Compressed", 10) && !bytes[count - 1u]);
    puts("PASS ramoops geometry, Linux record decoding, wrap and malformed records");
}

/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/spinlock.h>
#include <reliefnt/console.h>
#include <reliefnt/export.h>
#include <linux/futex.h>
#include <reliefnt/kthread.h>
#include <linux/kthread.h>
#include <reliefnt/random.h>
#include <reliefnt/sched.h>
#include <reliefnt/smp.h>
#include <reliefnt/time.h>
#include <reliefnt/wait.h>
#include <linux/errno.h>
#include <linux/wait.h>
extern wait_queue_head_t crng_init_wait;
#include "internal.h"
#include "jitterentropy.h"

static DEFINE_RAW_SPINLOCK(random_lock);
static uint8_t random_key[SHA3_256_BYTES];
static bool random_ready;

enum random_source {
    RANDOM_UNCREDITED,
    RANDOM_RDSEED,
    RANDOM_RDRAND,
    RANDOM_JITTER,
};

/** @brief Read one x86 capability leaf with subleaf zero. */
static void random_cpuid(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c)
{
    uint32_t d;
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(d) : "a"(leaf), "c"(0));
}

/** @brief Obtain distinct words from one advertised hardware entropy source. */
static bool random_cpu_seed(uint64_t seed[4], bool rdseed)
{
    for (unsigned int i = 0; i < 4; ++i) {
        unsigned char ready = 0;
        for (unsigned int attempt = 0; attempt < 10 && !ready; ++attempt) {
            if (rdseed)
                __asm__ volatile("rdseed %0; setc %1" : "=r"(seed[i]), "=qm"(ready));
            else
                __asm__ volatile("rdrand %0; setc %1" : "=r"(seed[i]), "=qm"(ready));
        }
        if (!ready || (i && seed[i] == seed[i - 1])) return false;
    }
    return true;
}

/** @brief Mix a digest into the generator key and publish readiness once. */
static void random_mix_digest(const uint8_t digest[SHA3_256_BYTES], enum random_source source)
{
    struct sha3_256 hash = {0};
    uint64_t flags;
    raw_spin_lock_irqsave(&random_lock, flags);
    sha3_256_update(&hash, random_key, sizeof(random_key));
    sha3_256_update(&hash, digest, SHA3_256_BYTES);
    sha3_256_final(&hash, random_key);
    bool newly_ready = source != RANDOM_UNCREDITED && !kernel_random_ready();
    if (newly_ready) __atomic_store_n(&random_ready, true, __ATOMIC_RELEASE);
    raw_spin_unlock_irqrestore(&random_lock, flags);

    if (newly_ready) {
        const char *name = source == RANDOM_RDSEED ? "RDSEED" :
            source == RANDOM_RDRAND ? "RDRAND" : "CPU timing jitter";
        console_info("[random] crng ready source=%s\n", name);
        wake_up_interruptible(&crng_init_wait);
        kernel_poll_readiness_notify();
    }
}

/** @copydoc kernel_random_ready */
bool kernel_random_ready(void)
{
    return __atomic_load_n(&random_ready, __ATOMIC_ACQUIRE);
}

void kernel_random_mix(const void *buffer, size_t length)
{
    if (!length) return;
    struct sha3_256 hash = {0};
    uint8_t digest[SHA3_256_BYTES];
    sha3_256_update(&hash, buffer, length);
    sha3_256_final(&hash, digest);
    random_mix_digest(digest, RANDOM_UNCREDITED);
    random_memzero(digest, sizeof(digest));
}

/** @brief Sample optional hardware or an independent, tested timing source. */
static void random_reseed(void)
{
    uint64_t seed[4];
    uint32_t max_leaf, unused, leaf1, leaf7 = 0;

    random_cpuid(0, &max_leaf, &unused, &leaf1);
    random_cpuid(1, &unused, &unused, &leaf1);
    if (max_leaf >= 7) random_cpuid(7, &unused, &leaf7, &unused);

    if ((leaf7 & (1u << 18)) && random_cpu_seed(seed, true))
        random_mix_digest((const uint8_t *)seed, RANDOM_RDSEED);
    else if ((leaf1 & (1u << 30)) && random_cpu_seed(seed, false))
        random_mix_digest((const uint8_t *)seed, RANDOM_RDRAND);
    else if (random_jitter_seed((uint8_t *)seed))
        random_mix_digest((const uint8_t *)seed, RANDOM_JITTER);
    random_memzero(seed, sizeof(seed));
}

void kernel_random_init(void)
{
    unsigned long long early_samples[16];

    /* Make early output depend on this boot, but only credit a tested source. */
    for (unsigned int i = 0; i < 16; ++i)
        jent_get_nstime(&early_samples[i]);
    kernel_random_mix(early_samples, sizeof(early_samples));
    random_memzero(early_samples, sizeof(early_samples));
    random_reseed();
    if (!kernel_random_ready())
        console_warn("[random] crng awaiting a healthy entropy source\n");
}

/** @brief Retry initialization or reseed using an unlocked kernel worker. */
static int random_worker(void *unused)
{
    (void)unused;
    while (!kthread_should_stop()) {
        uint64_t delay = (kernel_random_ready() ? 60 : 1) * RELIEFNT_TICK_HZ;
        if (kthread_sleep_until(time_ticks() + delay) < 0) break;
        if (!kthread_should_stop()) random_reseed();
    }
    return 0;
}

void kernel_random_start_worker(void)
{
    struct task_struct *thread = kthread_run(random_worker, NULL, "random");
    if (IS_ERR(thread))
        console_warn("[random] cannot start reseed worker ret=%d\n", (int)PTR_ERR(thread));
}

int kernel_random_wait(bool nonblocking)
{
    if (kernel_random_ready()) return 0;
    if (nonblocking) return -LINUX_EAGAIN;

    struct task_struct *task = sched_current_task();
    if (!task) return -LINUX_ESRCH;
    kernel_poll_wait_remove(task);
    for (;;) {
        uint64_t generation = kernel_poll_readiness_generation();
        if (kernel_random_ready()) return 0;
        if (sched_task_pending(task) & ~task->blocked_signals) return -LINUX_EINTR;
        int parked = kernel_poll_wait_current(generation, 0);
        if (parked > 0) return KERNEL_SYSCALL_BLOCKED;
        if (parked < 0) return parked;
    }
}

/** @copydoc kernel_random_fill */
int kernel_random_fill(void *buffer, size_t length)
{
    if (!length) return 0;
    if (!buffer) return -LINUX_EFAULT;

    uint8_t block[64], stream_key[32];
    uint8_t *destination = buffer;
    uint64_t flags, counter = 0;

    /* Erase the old global key before letting a different reader proceed. */
    raw_spin_lock_irqsave(&random_lock, flags);
    random_chacha_block(random_key, 0, block);
    __builtin_memcpy(random_key, block, sizeof(random_key));
    __builtin_memcpy(stream_key, block + sizeof(random_key), sizeof(stream_key));
    raw_spin_unlock_irqrestore(&random_lock, flags);

    while (length) {
        random_chacha_block(stream_key, counter++, block);
        size_t count = length < sizeof(block) ? length : sizeof(block);
        __builtin_memcpy(destination, block, count);
        destination += count;
        length -= count;
    }
    random_memzero(stream_key, sizeof(stream_key));
    random_memzero(block, sizeof(block));
    return 0;
}

EXPORT_SYMBOL(kernel_random_ready);
EXPORT_SYMBOL(kernel_random_fill);

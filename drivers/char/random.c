/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/random.h>
#include <linux/init.h>
#include <linux/sysctl.h>
#include <linux/uuid.h>
#include <linux/capability.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/poll.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <reliefnt/random.h>

DECLARE_WAIT_QUEUE_HEAD(crng_init_wait);

bool rng_is_initialized(void)
{
    return kernel_random_ready();
}
EXPORT_SYMBOL(rng_is_initialized);

void add_device_randomness(const void *buf, size_t len)
{
    kernel_random_mix(buf, len);
}
EXPORT_SYMBOL(add_device_randomness);

void get_random_bytes(void *buf, size_t len)
{
    (void)kernel_random_fill(buf, len);
}
EXPORT_SYMBOL(get_random_bytes);

#define RANDOM_VALUE(type)                  \
    type get_random_##type(void)            \
    {                                       \
        type value;                         \
        get_random_bytes(&value, sizeof(value)); \
        return value;                       \
    }                                       \
    EXPORT_SYMBOL(get_random_##type)
RANDOM_VALUE(u8);
RANDOM_VALUE(u16);
RANDOM_VALUE(u32);
RANDOM_VALUE(u64);

u32 __get_random_u32_below(u32 ceil)
{
    if (!ceil) return get_random_u32();
    u32 threshold = (0U - ceil) % ceil;
    u64 value;
    do {
        value = (u64)get_random_u32() * ceil;
    } while ((u32)value < threshold);
    return value >> 32;
}
EXPORT_SYMBOL(__get_random_u32_below);

static ssize_t get_random_bytes_user(struct iov_iter *to)
{
    unsigned char bytes[256];
    size_t done = 0;
    while (iov_iter_count(to)) {
        size_t n = iov_iter_count(to);
        if (n > sizeof(bytes))
            n = sizeof(bytes);
        get_random_bytes(bytes, n);
        size_t copied = copy_to_iter(bytes, n, to);
        memzero_explicit(bytes, n);
        done += copied;
        if (copied < n)
            return done ? (ssize_t)done : -EFAULT;
    }
    return done;
}

static ssize_t random_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
    if (!iov_iter_count(to))
        return 0;
    int rc = kernel_random_wait((iocb->ki_filp->f_flags & O_NONBLOCK) || (iocb->ki_flags & IOCB_NOWAIT));
    return rc ? rc : get_random_bytes_user(to);
}

static ssize_t urandom_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
    (void)iocb;
    return get_random_bytes_user(to);
}

static ssize_t random_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
    (void)iocb;
    unsigned char bytes[256];
    size_t done = 0;
    while (iov_iter_count(from)) {
        size_t n = copy_from_iter(bytes, sizeof(bytes), from);
        if (!n)
            return done ? (ssize_t)done : -EFAULT;
        add_device_randomness(bytes, n);
        memzero_explicit(bytes, n);
        done += n;
    }
    return done;
}

static __poll_t random_poll(struct file *file, poll_table *wait)
{
    poll_wait(file, &crng_init_wait, wait);
    return rng_is_initialized() ? POLLIN | POLLRDNORM : POLLOUT | POLLWRNORM;
}

static long random_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    (void)file;
    int __user *p = (void __user *)arg;
    switch (cmd) {
    case RNDGETENTCNT:
        return put_user(rng_is_initialized() ? 256 : 0, p);
    case RNDZAPENTCNT:
    case RNDCLEARPOOL:
        return capable(CAP_SYS_ADMIN) ? 0 : -EPERM;
    default:
        return -EINVAL;
    }
}

const struct file_operations random_fops = {
    .read_iter = random_read_iter,
    .write_iter = random_write_iter,
    .poll = random_poll,
    .llseek = noop_llseek,
    .unlocked_ioctl = random_ioctl,
};
const struct file_operations urandom_fops = {
    .read_iter = urandom_read_iter,
    .write_iter = random_write_iter,
    .llseek = noop_llseek,
    .unlocked_ioctl = random_ioctl,
};

#ifdef CONFIG_PROC_SYSCTL
static uuid_t boot_id;
static int sysctl_poolsize = 256;

static int proc_do_uuid(const struct ctl_table *table, int write, void *buffer,
                        size_t *lenp, loff_t *ppos)
{
    static const char hex[] = "0123456789abcdef";
    static DEFINE_SPINLOCK(boot_id_lock);
    uuid_t id;
    char text[UUID_STRING_LEN + 1];
    if (write) return -EPERM;
    if (!*lenp || *ppos > UUID_STRING_LEN) {
        *lenp = 0;
        return 0;
    }
    if (table->data) {
        spin_lock(&boot_id_lock);
        if (!boot_id.b[8]) uuid_gen(&boot_id);
        id = boot_id;
        spin_unlock(&boot_id_lock);
    } else {
        uuid_gen(&id);
    }
    char *p = text;
    for (size_t i = 0; i < sizeof(id.b); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) *p++ = '-';
        *p++ = hex[id.b[i] >> 4];
        *p++ = hex[id.b[i] & 15];
    }
    *p = 0;
    struct ctl_table tmp = { .data = text, .maxlen = sizeof(text) };
    return proc_dostring(&tmp, 0, buffer, lenp, ppos);
}

static int proc_do_entropy(const struct ctl_table *table, int write, void *buffer,
                           size_t *lenp, loff_t *ppos)
{
    int bits = rng_is_initialized() ? sysctl_poolsize : 0;
    struct ctl_table tmp = { .data = &bits, .maxlen = sizeof(bits) };
    if (write) return -EPERM;
    return proc_dointvec(&tmp, 0, buffer, lenp, ppos);
}

static struct ctl_table random_table[] = {
    { .procname = "poolsize", .mode = 0444, .data = &sysctl_poolsize,
      .maxlen = sizeof(int), .proc_handler = proc_dointvec },
    { .procname = "entropy_avail", .mode = 0444, .proc_handler = proc_do_entropy },
    { .procname = "boot_id", .mode = 0444, .data = &boot_id, .proc_handler = proc_do_uuid },
    { .procname = "uuid", .mode = 0444, .proc_handler = proc_do_uuid },
};

static int __init random_sysctl_init(void)
{
    register_sysctl_init("kernel/random", random_table);
    return 0;
}
device_initcall(random_sysctl_init);
#endif

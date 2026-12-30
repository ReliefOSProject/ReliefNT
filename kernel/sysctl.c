/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/sysctl.h>
#include <linux/bitmap.h>
#include <linux/compiler.h>
#include <linux/ctype.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>

const int sysctl_vals[] = { 0, 1, 2, 3, 4, 100, 200, 1000, 3000, __INT_MAX__, 65535, -1 };
EXPORT_SYMBOL(sysctl_vals);
const unsigned long sysctl_long_vals[] = { 0, 1, __LONG_MAX__ };
EXPORT_SYMBOL_GPL(sysctl_long_vals);
static int sysctl_writes_strict = 1;

static size_t put_text(char *buf, size_t len, const char *text, size_t n)
{
    if (n > len) n = len;
    if (n) memcpy(buf, text, n);
    return n;
}

int proc_dostring(const struct ctl_table *table, int write, void *buffer, size_t *lenp, loff_t *ppos)
{
    char *str = table->data;
    if (*ppos < 0) return -EINVAL;
    if (!str || table->maxlen <= 0 || !*lenp) {
        *lenp = 0;
        return 0;
    }
    size_t len = strnlen(str, table->maxlen);
    if (write) {
        size_t offset = READ_ONCE(sysctl_writes_strict) > 0 ? (size_t)*ppos : 0;
        if (offset <= len && offset < (size_t)table->maxlen) {
            size_t n = 0;
            char *input = buffer;
            while (n < *lenp && input[n] && input[n] != '\n' && offset + n + 1 < (size_t)table->maxlen)
                ++n;
            memcpy(str + offset, input, n);
            str[offset + n] = 0;
        }
    } else {
        size_t count = 0;
        if ((size_t)*ppos <= len) {
            count = put_text(buffer, *lenp, str + *ppos, len - *ppos);
            if (count < *lenp) ((char *)buffer)[count++] = '\n';
        }
        *lenp = count;
    }
    *ppos += *lenp;
    return 0;
}
EXPORT_SYMBOL(proc_dostring);

enum sysctl_number { CTL_INT, CTL_UINT, CTL_ULONG };
enum sysctl_unit { UNIT_RAW, UNIT_SEC, UNIT_MSEC, UNIT_USERHZ };

static int store_number(const struct ctl_table *table, unsigned int i, const char *text,
                        enum sysctl_number type, enum sysctl_unit unit, bool bounds)
{
    if (type == CTL_INT) {
        int val;
        if (kstrtoint(text, 0, &val)) return -EINVAL;
        s64 scaled = val;
        if (unit == UNIT_SEC) scaled *= (s64)HZ;
        if (unit == UNIT_MSEC) scaled = (scaled * (s64)HZ + (val < 0 ? -999 : 999)) / 1000;
        if (unit == UNIT_USERHZ) scaled = scaled * (s64)HZ / 100;
        if (scaled < -__INT_MAX__ - 1LL || scaled > __INT_MAX__) return -EINVAL;
        if (bounds && ((table->extra1 && scaled < *(int *)table->extra1) ||
                       (table->extra2 && scaled > *(int *)table->extra2))) return -EINVAL;
        WRITE_ONCE(((int *)table->data)[i], (int)scaled);
        return 0;
    }
    unsigned long val;
    if (kstrtoul(text, 0, &val)) return -EINVAL;
    if (type == CTL_UINT) {
        if (val > UINT32_MAX || (bounds && ((table->extra1 && val < *(unsigned int *)table->extra1) ||
            (table->extra2 && val > *(unsigned int *)table->extra2)))) return -EINVAL;
        WRITE_ONCE(((unsigned int *)table->data)[i], (unsigned int)val);
    } else {
        if (unit == UNIT_MSEC) val = val / 1000 * HZ + val % 1000 * HZ / 1000;
        if ((table->extra1 && val < *(unsigned long *)table->extra1) ||
            (table->extra2 && val > *(unsigned long *)table->extra2)) return -EINVAL;
        WRITE_ONCE(((unsigned long *)table->data)[i], val);
    }
    return 0;
}

static size_t show_number(const struct ctl_table *table, unsigned int i, char *text,
                          enum sysctl_number type, enum sysctl_unit unit)
{
    if (type == CTL_INT) {
        long val = READ_ONCE(((int *)table->data)[i]);
        if (unit == UNIT_SEC) val /= (long)HZ;
        if (unit == UNIT_MSEC) val = val * 1000 / (long)HZ;
        if (unit == UNIT_USERHZ) val = val * 100 / (long)HZ;
        return scnprintf(text, 32, "%ld", val);
    }
    unsigned long val = type == CTL_UINT ? READ_ONCE(((unsigned int *)table->data)[i]) :
                                            READ_ONCE(((unsigned long *)table->data)[i]);
    if (unit == UNIT_MSEC) val = val * 1000 / HZ;
    return scnprintf(text, 32, "%lu", val);
}

static int do_proc_vec(const struct ctl_table *table, int write, void *buffer,
                       size_t *lenp, loff_t *ppos, enum sysctl_number type,
                       enum sysctl_unit unit, bool bounds)
{
    size_t width = type == CTL_ULONG ? sizeof(unsigned long) : sizeof(int);
    if (*ppos < 0) return -EINVAL;
    if (!table->data || table->maxlen <= 0 || !*lenp || (!write && *ppos)) {
        *lenp = 0;
        return 0;
    }
    if (table->maxlen % width || (type == CTL_UINT && table->maxlen != (int)width)) return -EINVAL;
    if (write && *ppos && READ_ONCE(sysctl_writes_strict) > 0) {
        *ppos += *lenp;
        return 0;
    }
    unsigned int count = table->maxlen / width;
    size_t used = 0;
    char *p = buffer;
    char text[32];
    for (unsigned int i = 0; i < count && used < *lenp; ++i) {
        if (write) {
            while (used < *lenp && isspace(p[used])) ++used;
            if (used == *lenp) {
                if (!i) return -EINVAL;
                break;
            }
            size_t start = used;
            while (used < *lenp && !isspace(p[used]) && p[used]) ++used;
            size_t len = used - start;
            if (!len || len >= sizeof(text)) return -EINVAL;
            memcpy(text, p + start, len);
            text[len] = 0;
            int ret = store_number(table, i, text, type, unit, bounds);
            if (ret) return ret;
        } else {
            if (i) p[used++] = '\t';
            size_t len = show_number(table, i, text, type, unit);
            used += put_text(p + used, *lenp - used, text, len);
        }
    }
    if (write) {
        while (used < *lenp && isspace(p[used])) ++used;
    } else if (used < *lenp) {
        p[used++] = '\n';
    }
    *lenp = used;
    *ppos += used;
    return 0;
}

#define PROC_VEC(fn, type, unit, bounds) \
    int fn(const struct ctl_table *t, int w, void *buf, size_t *len, loff_t *pos) \
    { return do_proc_vec(t, w, buf, len, pos, type, unit, bounds); } \
    EXPORT_SYMBOL(fn)
PROC_VEC(proc_dointvec, CTL_INT, UNIT_RAW, false);
PROC_VEC(proc_dointvec_minmax, CTL_INT, UNIT_RAW, true);
PROC_VEC(proc_douintvec, CTL_UINT, UNIT_RAW, false);
PROC_VEC(proc_douintvec_minmax, CTL_UINT, UNIT_RAW, true);
PROC_VEC(proc_dointvec_jiffies, CTL_INT, UNIT_SEC, false);
PROC_VEC(proc_dointvec_ms_jiffies, CTL_INT, UNIT_MSEC, false);
PROC_VEC(proc_dointvec_ms_jiffies_minmax, CTL_INT, UNIT_MSEC, true);
PROC_VEC(proc_dointvec_userhz_jiffies, CTL_INT, UNIT_USERHZ, false);
PROC_VEC(proc_doulongvec_minmax, CTL_ULONG, UNIT_RAW, true);
PROC_VEC(proc_doulongvec_ms_jiffies_minmax, CTL_ULONG, UNIT_MSEC, true);

int proc_dobool(const struct ctl_table *t, int write, void *buffer, size_t *lenp, loff_t *ppos)
{
    if (!t->data || t->maxlen != sizeof(bool)) return -EINVAL;
    int val = READ_ONCE(*(bool *)t->data);
    struct ctl_table tmp = *t;
    tmp.data = &val;
    tmp.maxlen = sizeof(val);
    int ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
    if (!ret && write) WRITE_ONCE(*(bool *)t->data, !!val);
    return ret;
}
EXPORT_SYMBOL(proc_dobool);

int proc_dou8vec_minmax(const struct ctl_table *t, int write, void *buffer, size_t *lenp, loff_t *ppos)
{
    if (!t->data || t->maxlen != 1) return -EINVAL;
    unsigned int val = READ_ONCE(*(u8 *)t->data);
    unsigned int max = 255;
    struct ctl_table tmp = *t;
    tmp.data = &val;
    tmp.maxlen = sizeof(val);
    if (!tmp.extra2 || *(unsigned int *)tmp.extra2 > max) tmp.extra2 = &max;
    int ret = proc_douintvec_minmax(&tmp, write, buffer, lenp, ppos);
    if (!ret && write) WRITE_ONCE(*(u8 *)t->data, (u8)val);
    return ret;
}
EXPORT_SYMBOL(proc_dou8vec_minmax);

int proc_do_large_bitmap(const struct ctl_table *t, int write, void *buffer, size_t *lenp, loff_t *ppos)
{
    unsigned long *bits = t->data ? *(unsigned long **)t->data : NULL;
    if (!bits || t->maxlen <= 0 || !*lenp || (!write && *ppos)) {
        *lenp = 0;
        return 0;
    }
    unsigned int n = t->maxlen;
    if (write) {
        char *text = kmalloc(*lenp + 1, GFP_KERNEL);
        if (!text) return -ENOMEM;
        memcpy(text, buffer, *lenp);
        text[*lenp] = 0;
        unsigned long *tmp = bitmap_zalloc(n, GFP_KERNEL);
        int ret = tmp ? bitmap_parselist(text, tmp, n) : -ENOMEM;
        if (!ret) {
            if (*ppos) bitmap_or(bits, bits, tmp, n);
            else bitmap_copy(bits, tmp, n);
        }
        bitmap_free(tmp);
        kfree(text);
        if (ret) return ret;
    } else {
        size_t used = 0;
        char *p = buffer;
        unsigned long start = find_first_bit(bits, n);
        while (used < *lenp && start < n) {
            char text[48];
            unsigned long end = find_next_zero_bit(bits, n, start + 1);
            int size = end == start + 1 ? scnprintf(text, sizeof(text), "%lu", start) :
                                          scnprintf(text, sizeof(text), "%lu-%lu", start, end - 1);
            if (used) p[used++] = ',';
            used += put_text(p + used, *lenp - used, text, size);
            start = find_next_bit(bits, n, end);
        }
        if (used < *lenp) p[used++] = '\n';
        *lenp = used;
    }
    *ppos += *lenp;
    return 0;
}
EXPORT_SYMBOL(proc_do_large_bitmap);

#ifdef CONFIG_PROC_SYSCTL
static struct ctl_table kern_table[] = {
    { .procname = "sysctl_writes_strict", .data = &sysctl_writes_strict, .maxlen = sizeof(int),
      .mode = 0644, .proc_handler = proc_dointvec_minmax, .extra1 = SYSCTL_NEG_ONE, .extra2 = SYSCTL_ONE },
};

static int __init sysctl_init(void)
{
    register_sysctl_init("kernel", kern_table);
    return 0;
}
late_initcall(sysctl_init);
#endif

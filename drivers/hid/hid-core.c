/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/hid.h>
#include <linux/hidraw.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sprintf.h>
#include <linux/sysfs.h>

/* Report descriptors use little-endian, bit-addressed data regardless of the bus. */
s32 hid_snto32(u32 value, unsigned int n)
{
    if (!n || n >= 32)
        return value;
    return (s32)(value << (32 - n)) >> (32 - n);
}
EXPORT_SYMBOL_GPL(hid_snto32);

u32 hid_field_extract(const struct hid_device *hdev, u8 *report, unsigned int offset, unsigned int n)
{
    (void)hdev;
    u32 result = 0;
    if (n > 32)
        n = 32;
    for (unsigned int i = 0; i < n; i++) {
        unsigned int pos = offset + i;
        result |= (u32)((report[pos / 8] >> (pos % 8)) & 1) << i;
    }
    return result;
}
EXPORT_SYMBOL_GPL(hid_field_extract);

static void set_bits(u8 *buf, unsigned int offset, unsigned int n, s32 value)
{
    for (unsigned int i = 0; i < n; i++) {
        unsigned int pos = offset + i;
        u8 mask = BIT(pos % 8);
        if (i < 32 ? ((u32)value >> i) & 1U : value < 0)
            buf[pos / 8] |= mask;
        else
            buf[pos / 8] &= ~mask;
    }
}

struct hid_report *hid_register_report(struct hid_device *hid, enum hid_report_type type,
                                       unsigned int id, unsigned int application)
{
    if ((unsigned int)type >= HID_REPORT_TYPES || id >= HID_MAX_IDS)
        return NULL;
    struct hid_report_enum *reports = &hid->report_enum[type];
    struct hid_report *report = reports->report_id_hash[id];
    if (report)
        return report;
    report = kzalloc(sizeof(*report), GFP_KERNEL);
    if (!report)
        return NULL;
    report->id = id;
    report->type = type;
    report->application = application;
    report->device = hid;
    INIT_LIST_HEAD(&report->field_entry_list);
    INIT_LIST_HEAD(&report->hidinput_list);
    list_add_tail(&report->list, &reports->report_list);
    reports->report_id_hash[id] = report;
    if (id)
        reports->numbered = 1;
    return report;
}
EXPORT_SYMBOL_GPL(hid_register_report);

static void hid_close_report(struct hid_device *hid)
{
    for (unsigned int type = 0; type < HID_REPORT_TYPES; type++) {
        struct hid_report_enum *reports = &hid->report_enum[type];
        struct hid_report *report, *tmp;
        list_for_each_entry_safe(report, tmp, &reports->report_list, list) {
            list_del(&report->list);
            reports->report_id_hash[report->id] = NULL;
            for (unsigned int i = 0; i < report->maxfield; i++)
                kfree(report->field[i]);
            kfree(report->field_entries);
            kfree(report);
        }
        reports->numbered = 0;
    }
    kfree(hid->rdesc);
    kfree(hid->collection);
    hid->rdesc = NULL;
    hid->rsize = 0;
    hid->collection = NULL;
    hid->maxcollection = hid->collection_size = hid->maxapplication = 0;
    hid->status &= ~HID_STAT_PARSED;
}

struct hid_parser {
    struct hid_device *device;
    struct hid_global global, global_stack[HID_GLOBAL_STACK_SIZE];
    unsigned int global_stack_ptr;
    struct hid_local local;
    int collection;
    bool scan, multitouch, win8;
};

static unsigned int application(struct hid_parser *p, unsigned int type)
{
    const struct hid_collection *c = p->device->collection;
    for (int i = p->collection; i >= 0; i = c[i].parent_idx)
        if (c[i].type == type)
            return c[i].usage;
    return 0;
}

static int open_collection(struct hid_parser *p, unsigned int type)
{
    struct hid_device *hid = p->device;
    if (hid->maxcollection == hid->collection_size) {
        unsigned int size = hid->collection_size ? 2 * hid->collection_size : 16;
        struct hid_collection *c = kcalloc(size, sizeof(*c), GFP_KERNEL);
        if (!c)
            return -ENOMEM;
        if (hid->collection)
            memcpy(c, hid->collection, hid->maxcollection * sizeof(*c));
        kfree(hid->collection);
        hid->collection = c;
        hid->collection_size = size;
    }
    struct hid_collection *c = &hid->collection[hid->maxcollection];
    c->parent_idx = p->collection;
    c->level = p->collection < 0 ? 0 : hid->collection[p->collection].level + 1;
    c->type = type;
    c->usage = p->local.usage_index ? p->local.usage[0] : 0;
    if (type == HID_COLLECTION_APPLICATION)
        hid->maxapplication++;
    p->collection = hid->maxcollection++;
    return 0;
}

static int add_usage(struct hid_parser *p, u32 usage, unsigned int bytes)
{
    struct hid_local *l = &p->local;
    unsigned int i = l->usage_index;
    if (i == HID_MAX_USAGES)
        return -EINVAL;
    l->usage[i] = usage;
    l->usage_size[i] = bytes;
    l->collection_index[i] = p->collection < 0 ? 0 : p->collection;
    l->usage_index++;
    return 0;
}

static int hid_parser_local(struct hid_parser *p, unsigned int tag, u32 data, unsigned int bytes)
{
    struct hid_local *l = &p->local;
    if (tag == 10) {
        if (data) {
            if (l->delimiter_depth)
                return -EINVAL;
            l->delimiter_depth++;
            l->delimiter_branch++;
        } else {
            if (!l->delimiter_depth)
                return -EINVAL;
            l->delimiter_depth--;
        }
        return 0;
    }
    if (l->delimiter_branch > 1)
        return 0;
    u32 usage = bytes < 4 ? data | (p->global.usage_page << 16) : data;
    switch (tag) {
    case 0:
        return add_usage(p, usage, bytes);
    case 1:
        l->usage_minimum = usage;
        break;
    case 2:
        if (usage < l->usage_minimum || usage - l->usage_minimum >= HID_MAX_USAGES - l->usage_index)
            return -EINVAL;
        for (unsigned int i = 0; i <= usage - l->usage_minimum; i++)
            add_usage(p, l->usage_minimum + i, bytes);
        break;
    }
    return 0;
}

static int hid_parser_global(struct hid_parser *p, unsigned int tag, u32 data, unsigned int bytes)
{
    struct hid_global *g = &p->global;
    s32 s = hid_snto32(data, 8 * bytes);
    switch (tag) {
    case 0: g->usage_page = data; break;
    case 1: g->logical_minimum = s; break;
    case 2: g->logical_maximum = g->logical_minimum < 0 ? s : (s32)data; break;
    case 3: g->physical_minimum = s; break;
    case 4: g->physical_maximum = g->physical_minimum < 0 ? s : (s32)data; break;
    case 5: g->unit_exponent = data < 16 ? hid_snto32(data, 4) : s; break;
    case 6: g->unit = data; break;
    case 7:
        if (data > 256)
            return -EINVAL;
        g->report_size = data;
        break;
    case 8:
        if (!data || data >= HID_MAX_IDS)
            return -EINVAL;
        g->report_id = data;
        break;
    case 9:
        if (data > HID_MAX_USAGES)
            return -EINVAL;
        g->report_count = data;
        break;
    case 10:
        if (p->global_stack_ptr == HID_GLOBAL_STACK_SIZE)
            return -EINVAL;
        p->global_stack[p->global_stack_ptr++] = *g;
        break;
    case 11:
        if (!p->global_stack_ptr)
            return -EINVAL;
        *g = p->global_stack[--p->global_stack_ptr];
        break;
    default:
        return -EINVAL;
    }
    return 0;
}

static int add_field(struct hid_parser *p, enum hid_report_type type, u32 flags)
{
    struct hid_device *hid = p->device;
    struct hid_global *g = &p->global;
    struct hid_local *l = &p->local;
    if (p->scan) {
        for (unsigned int i = 0; i < l->usage_index; i++) {
            if (type == HID_INPUT_REPORT && l->usage[i] == HID_DG_CONTACTID)
                p->multitouch = true;
            if (type == HID_FEATURE_REPORT && l->usage[i] == 0xff0000c5 &&
                g->report_size == 8 && g->report_count == 256)
                p->win8 = true;
        }
        return 0;
    }
    unsigned int app = application(p, HID_COLLECTION_APPLICATION);
    struct hid_report *r = hid_register_report(hid, type, g->report_id, app);
    if (!r)
        return -ENOMEM;
    unsigned int offset = r->size;
    unsigned int limit = hid->ll_driver ? hid->ll_driver->max_buffer_size : 0;
    if (!limit || limit > HID_MAX_BUFFER_SIZE)
        limit = HID_MAX_BUFFER_SIZE;
    r->size += g->report_size * g->report_count;
    if (hid_report_len(r) > limit || r->maxfield >= HID_MAX_FIELDS)
        return -EINVAL;
    if (!l->usage_index || !g->report_count || !g->report_size)
        return 0;
    if (g->logical_minimum < 0 ? g->logical_maximum < g->logical_minimum :
        (u32)g->logical_maximum < (u32)g->logical_minimum)
        return -EINVAL;
    unsigned int n = l->usage_index > g->report_count ? l->usage_index : g->report_count;
    struct hid_field *f = kzalloc(sizeof(*f) + n * sizeof(struct hid_usage) +
                                 g->report_count * 3 * sizeof(s32), GFP_KERNEL);
    if (!f)
        return -ENOMEM;
    f->usage = (struct hid_usage *)(f + 1);
    f->value = (s32 *)(f->usage + n);
    f->new_value = f->value + g->report_count;
    f->usages_priorities = f->new_value + g->report_count;
    f->physical = application(p, HID_COLLECTION_PHYSICAL);
    f->logical = application(p, HID_COLLECTION_LOGICAL);
    f->application = app;
    f->maxusage = n;
    f->flags = flags;
    f->report_type = type;
    f->report_offset = offset;
    f->report_size = g->report_size;
    f->report_count = g->report_count;
    f->logical_minimum = g->logical_minimum;
    f->logical_maximum = g->logical_maximum;
    f->physical_minimum = g->physical_minimum;
    f->physical_maximum = g->physical_maximum;
    f->unit_exponent = g->unit_exponent;
    f->unit = g->unit;
    f->report = r;
    f->index = r->maxfield;
    for (unsigned int i = 0; i < n; i++) {
        unsigned int j = i < l->usage_index ? i : l->usage_index - 1;
        f->usage[i] = (struct hid_usage){
            .hid = l->usage[j], .usage_index = i, .collection_index = l->collection_index[j],
            .resolution_multiplier = 1, .wheel_factor = 1,
        };
    }
    r->field[r->maxfield++] = f;
    return 0;
}

static int hid_parser_main(struct hid_parser *p, unsigned int tag, u32 data)
{
    if (p->local.delimiter_depth)
        return -EINVAL;
    int ret = 0;
    switch (tag) {
    case 8: ret = add_field(p, HID_INPUT_REPORT, data); break;
    case 9: ret = add_field(p, HID_OUTPUT_REPORT, data); break;
    case 10: ret = open_collection(p, data & 0xff); break;
    case 11: ret = add_field(p, HID_FEATURE_REPORT, data); break;
    case 12:
        if (p->collection < 0)
            return -EINVAL;
        p->collection = p->device->collection[p->collection].parent_idx;
        break;
    }
    p->local.usage_index = p->local.usage_minimum = p->local.delimiter_branch = 0;
    return ret;
}

static int parse_descriptor(struct hid_device *hid, const u8 *data, unsigned int len, bool scan)
{
    struct hid_parser *p = kvzalloc(sizeof(*p), GFP_KERNEL);
    if (!p)
        return -ENOMEM;
    p->device = hid;
    p->collection = -1;
    p->scan = scan;
    int err = 0;
    for (unsigned int i = 0; i < len && !err; ) {
        u8 prefix = data[i++];
        unsigned int bytes = (prefix & 3) == 3 ? 4 : prefix & 3;
        unsigned int tag = prefix >> 4;
        if (prefix == 0xfe || len - i < bytes) {
            err = -EINVAL;
            break;
        }
        u32 v = 0;
        for (unsigned int b = 0; b < bytes; b++)
            v |= (u32)data[i++] << (8 * b);
        switch ((prefix >> 2) & 3) {
        case 0: err = hid_parser_main(p, tag, v); break;
        case 1: err = hid_parser_global(p, tag, v, bytes); break;
        case 2: err = hid_parser_local(p, tag, v, bytes); break;
        }
    }
    if (p->collection != -1 || p->local.delimiter_depth)
        err = -EINVAL;
    if (scan) {
        hid->group = p->multitouch ? (p->win8 ? HID_GROUP_MULTITOUCH_WIN_8 : HID_GROUP_MULTITOUCH)
                                   : HID_GROUP_GENERIC;
        hid_close_report(hid);
    }
    kvfree(p);
    return err;
}

int hid_parse_report(struct hid_device *hid, const u8 *start, unsigned int size)
{
    if (!size || !start || size > HID_MAX_DESCRIPTOR_SIZE)
        return -EINVAL;
    u8 *copy = kmemdup(start, size, GFP_KERNEL);
    if (!copy)
        return -ENOMEM;
    kfree(hid->dev_rdesc);
    hid->dev_rdesc = copy;
    hid->dev_rsize = size;
    return 0;
}
EXPORT_SYMBOL_GPL(hid_parse_report);

int hid_open_report(struct hid_device *hid)
{
    if (hid->status & HID_STAT_PARSED)
        return -EBUSY;
    if (!hid->dev_rdesc)
        return -ENODEV;
    unsigned int size = hid->dev_rsize;
    u8 *buf = kmemdup(hid->dev_rdesc, size, GFP_KERNEL);
    if (!buf)
        return -ENOMEM;
    const u8 *desc = buf;
    if (hid->driver && hid->driver->report_fixup)
        desc = hid->driver->report_fixup(hid, buf, &size);
    if (!desc || !size || size > HID_MAX_DESCRIPTOR_SIZE || (desc == buf && size > hid->dev_rsize)) {
        kfree(buf);
        return -EINVAL;
    }
    hid->rdesc = desc == buf ? buf : kmemdup(desc, size, GFP_KERNEL);
    if (desc != buf)
        kfree(buf);
    if (!hid->rdesc)
        return -ENOMEM;
    hid->rsize = size;
    int ret = parse_descriptor(hid, hid->rdesc, size, false);
    if (ret)
        hid_close_report(hid);
    else
        hid->status |= HID_STAT_PARSED;
    return ret;
}
EXPORT_SYMBOL_GPL(hid_open_report);

struct hid_field *hid_find_field(struct hid_device *hid, unsigned int type,
                                 unsigned int app, unsigned int usage)
{
    if (type >= HID_REPORT_TYPES)
        return NULL;
    struct hid_report *r;
    list_for_each_entry(r, &hid->report_enum[type].report_list, list)
        for (unsigned int i = 0; i < r->maxfield; i++) {
            struct hid_field *f = r->field[i];
            if (app && f->application != app)
                continue;
            for (unsigned int j = 0; j < f->maxusage; j++)
                if (f->usage[j].hid == usage)
                    return f;
        }
    return NULL;
}
EXPORT_SYMBOL_GPL(hid_find_field);

struct hid_report *hid_validate_values(struct hid_device *hid, enum hid_report_type type,
                                        unsigned int id, unsigned int index, unsigned int count)
{
    if ((unsigned int)type >= HID_REPORT_TYPES || id >= HID_MAX_IDS)
        return NULL;
    struct hid_report *r = hid->report_enum[type].report_id_hash[id];
    return r && index < r->maxfield && r->field[index]->report_count >= count ? r : NULL;
}
EXPORT_SYMBOL_GPL(hid_validate_values);

int hid_set_field(struct hid_field *field, unsigned int offset, s32 value)
{
    if (!field || offset >= field->report_count ||
        (field->logical_minimum < 0 && hid_snto32(value, field->report_size) != value))
        return -EINVAL;
    field->value[offset] = value;
    return 0;
}
EXPORT_SYMBOL_GPL(hid_set_field);

u8 *hid_alloc_report_buf(struct hid_report *report, gfp_t flags)
{
    return kzalloc(hid_report_len(report) + 7, flags);
}
EXPORT_SYMBOL_GPL(hid_alloc_report_buf);

void hid_output_report(struct hid_report *r, u8 *data)
{
    if (r->id)
        *data++ = r->id;
    memset(data, 0, (r->size + 7) / 8);
    for (unsigned int i = 0; i < r->maxfield; i++) {
        struct hid_field *f = r->field[i];
        for (unsigned int j = 0; j < f->report_count; j++)
            set_bits(data, f->report_offset + j * f->report_size, f->report_size, f->value[j]);
    }
}
EXPORT_SYMBOL_GPL(hid_output_report);

static bool hid_match_usage(const struct hid_usage_id *ids, const struct hid_usage *u)
{
    if (!ids)
        return true;
    for (; ids->usage_hid != (u32)HID_TERMINATOR; ids++)
        if ((ids->usage_hid == (u32)HID_ANY_ID || ids->usage_hid == u->hid) &&
            (ids->usage_type == (u32)HID_ANY_ID || ids->usage_type == u->type) &&
            (ids->usage_code == (u32)HID_ANY_ID || ids->usage_code == u->code))
            return true;
    return false;
}

static void hid_process_event(struct hid_device *hid, struct hid_field *field,
                              struct hid_usage *usage, s32 value)
{
    struct hid_driver *drv = hid->driver;
    if (drv && drv->event && hid_match_usage(drv->usage_table, usage) &&
        drv->event(hid, field, usage, value))
        return;
    if (hid->claimed & HID_CLAIMED_INPUT)
        hidinput_hid_event(hid, field, usage, value);
}

static bool contains_value(const s32 *values, unsigned int count, s32 value)
{
    for (unsigned int i = 0; i < count; i++)
        if (values[i] == value)
            return true;
    return false;
}

static struct hid_usage *array_usage(struct hid_field *field, s32 value)
{
    unsigned int index = (u32)value - (u32)field->logical_minimum;
    if (value < field->logical_minimum || value > field->logical_maximum ||
        index >= field->maxusage || !(field->usage[index].hid & HID_USAGE))
        return NULL;
    return &field->usage[index];
}

static void hid_input_field(struct hid_device *hid, struct hid_field *field, u8 *data, u32 bits)
{
    bool variable = field->flags & HID_MAIN_ITEM_VARIABLE;
    unsigned int count = field->report_count;
    for (unsigned int i = 0; i < count; i++) {
        unsigned int pos = field->report_offset + field->report_size * i;
        unsigned int width = pos < bits ? bits - pos : 0;
        if (width > field->report_size)
            width = field->report_size;
        u32 v = hid_field_extract(hid, data, pos, width);
        s32 value = field->logical_minimum < 0 ? hid_snto32(v, field->report_size) : (s32)v;
        field->new_value[i] = value;
        if (!variable) {
            struct hid_usage *u = array_usage(field, value);
            /* ErrorRollOver is not an empty keyboard report. */
            if (u && u->hid == (HID_UP_KEYBOARD | 1))
                return;
        }
    }
    if (!(field->flags & HID_MAIN_ITEM_CONSTANT) && !field->ignored) {
        for (unsigned int i = 0; i < count; i++) {
            s32 v = field->new_value[i];
            if (variable) {
                hid_process_event(hid, field, &field->usage[i], v);
                continue;
            }
            s32 prev = field->value[i];
            struct hid_usage *old = array_usage(field, prev);
            struct hid_usage *next = array_usage(field, v);
            if (old && !contains_value(field->new_value, count, prev))
                hid_process_event(hid, field, old, 0);
            if (next && !contains_value(field->value, count, v))
                hid_process_event(hid, field, next, 1);
        }
    }
    memcpy(field->value, field->new_value, count * sizeof(*field->value));
}

static struct hid_report *report_for_data(struct hid_device *hid, enum hid_report_type type,
                                          const u8 *data, u32 size)
{
    if (!size || !data || (unsigned int)type >= HID_REPORT_TYPES)
        return NULL;
    struct hid_report_enum *reports = &hid->report_enum[type];
    return reports->report_id_hash[reports->numbered ? data[0] : 0];
}

int hid_report_raw_event(struct hid_device *hid, enum hid_report_type type, u8 *data, u32 size,
                         int interrupt)
{
    (void)interrupt;
    struct hid_report *report = report_for_data(hid, type, data, size);
    if (!report || size > HID_MAX_BUFFER_SIZE)
        return -EINVAL;
    if (hid->claimed & HID_CLAIMED_HIDRAW) {
        int err = hidraw_report_event(hid, data, size);
        if (err)
            return err;
    }
    if (report->id) {
        data++;
        size--;
    }
    for (unsigned int i = 0; i < report->maxfield; i++)
        hid_input_field(hid, report->field[i], data, size * 8);
    if (hid->driver && hid->driver->report)
        hid->driver->report(hid, report);
    if (type == HID_INPUT_REPORT && (hid->claimed & HID_CLAIMED_INPUT))
        hidinput_report_event(hid, report);
    return 0;
}
EXPORT_SYMBOL_GPL(hid_report_raw_event);

static bool hid_match_report(const struct hid_report_id *ids, enum hid_report_type type)
{
    if (!ids)
        return true;
    for (; ids->report_type != (u32)HID_TERMINATOR; ids++)
        if (ids->report_type == (u32)HID_ANY_ID || ids->report_type == (u32)type)
            return true;
    return false;
}

int hid_input_report(struct hid_device *hid, enum hid_report_type type, u8 *data, u32 size,
                     int interrupt)
{
    if (down_trylock(&hid->driver_input_lock))
        return -EBUSY;
    int ret = -ENODEV;
    if (!hid->driver)
        goto out;
    struct hid_report *report = report_for_data(hid, type, data, size);
    if (!report || size > HID_MAX_BUFFER_SIZE) {
        ret = -EINVAL;
        goto out;
    }
    if (hid->driver->raw_event && hid_match_report(hid->driver->report_table, type)) {
        ret = hid->driver->raw_event(hid, report, data, size);
        if (ret < 0)
            goto out;
    }
    ret = hid_report_raw_event(hid, type, data, size, interrupt);
out:
    up(&hid->driver_input_lock);
    return ret;
}
EXPORT_SYMBOL_GPL(hid_input_report);

/* Reinitialize the bound driver after a transport reset in sleepable context. */
int hid_reset_resume(struct hid_device *hid)
{
    int ret = 0;

    down(&hid->driver_input_lock);
    if (hid->driver && hid->driver->reset_resume)
        ret = hid->driver->reset_resume(hid);
    up(&hid->driver_input_lock);
    return ret;
}
EXPORT_SYMBOL_GPL(hid_reset_resume);

int hid_hw_raw_request(struct hid_device *hid, unsigned char id, u8 *buf, size_t len,
                        unsigned char type, enum hid_class_request req)
{
    unsigned int limit = hid->ll_driver->max_buffer_size ?: HID_MAX_BUFFER_SIZE;
    if (!buf || !len || len > limit || type >= HID_REPORT_TYPES)
        return -EINVAL;
    if (!hid->ll_driver->raw_request)
        return -ENOSYS;
    return hid->ll_driver->raw_request(hid, id, buf, len, type, req);
}
EXPORT_SYMBOL_GPL(hid_hw_raw_request);

int hid_hw_output_report(struct hid_device *hid, u8 *buf, size_t len)
{
    if (!buf || !len || len > (hid->ll_driver->max_buffer_size ?: HID_MAX_BUFFER_SIZE))
        return -EINVAL;
    return hid->ll_driver->output_report ? hid->ll_driver->output_report(hid, buf, len) : -ENOSYS;
}
EXPORT_SYMBOL_GPL(hid_hw_output_report);

int __hid_request(struct hid_device *hid, struct hid_report *report, enum hid_class_request req)
{
    u8 *buf = hid_alloc_report_buf(report, GFP_KERNEL);
    if (!buf)
        return -ENOMEM;
    /* raw_request uses a zero report number prefix for unnumbered reports.
     * The parsed report and the interrupt stream omit that prefix. */
    unsigned int prefix = !report->id;
    if (req == HID_REQ_SET_REPORT)
        hid_output_report(report, buf + prefix);
    int ret = hid_hw_raw_request(hid, report->id, buf, hid_report_len(report) + prefix,
                                 report->type, req);
    if (ret > (int)prefix && req == HID_REQ_GET_REPORT)
        ret = hid_input_report(hid, report->type, buf + prefix, ret - prefix, 0);
    kfree(buf);
    return ret;
}
EXPORT_SYMBOL_GPL(__hid_request);

void hid_hw_request(struct hid_device *hid, struct hid_report *report, enum hid_class_request req)
{
    if (hid->ll_driver->request)
        hid->ll_driver->request(hid, report, req);
    else
        __hid_request(hid, report, req);
}
EXPORT_SYMBOL_GPL(hid_hw_request);

int hid_hw_open(struct hid_device *hid)
{
    int ret = 0;
    mutex_lock(&hid->ll_open_lock);
    if (!hid->ll_open_count && hid->ll_driver->open)
        ret = hid->ll_driver->open(hid);
    if (!ret)
        hid->ll_open_count++;
    mutex_unlock(&hid->ll_open_lock);
    return ret;
}
EXPORT_SYMBOL_GPL(hid_hw_open);

void hid_hw_close(struct hid_device *hid)
{
    mutex_lock(&hid->ll_open_lock);
    if (hid->ll_open_count && !--hid->ll_open_count && hid->ll_driver->close)
        hid->ll_driver->close(hid);
    mutex_unlock(&hid->ll_open_lock);
}
EXPORT_SYMBOL_GPL(hid_hw_close);

int hid_connect(struct hid_device *hid, unsigned int mask)
{
    if (hid->quirks & HID_QUIRK_HIDINPUT_FORCE)
        mask |= HID_CONNECT_HIDINPUT_FORCE | HID_CONNECT_HIDINPUT;
    if ((mask & HID_CONNECT_HIDINPUT) &&
        !hidinput_connect(hid, mask & HID_CONNECT_HIDINPUT_FORCE))
        hid->claimed |= HID_CLAIMED_INPUT;
    if ((mask & HID_CONNECT_HIDRAW) && !hidraw_connect(hid))
        hid->claimed |= HID_CLAIMED_HIDRAW;
    if (mask & HID_CONNECT_DRIVER)
        hid->claimed |= HID_CLAIMED_DRIVER;
    if (!hid->claimed && (!hid->driver || !hid->driver->raw_event))
        return -ENODEV;
    if ((mask & HID_CONNECT_FF) && hid->ff_init)
        hid->ff_init(hid);
    return 0;
}
EXPORT_SYMBOL_GPL(hid_connect);

void hid_disconnect(struct hid_device *hid)
{
    if (hid->claimed & HID_CLAIMED_INPUT)
        hidinput_disconnect(hid);
    if (hid->claimed & HID_CLAIMED_HIDRAW)
        hidraw_disconnect(hid);
    hid->claimed = 0;
}
EXPORT_SYMBOL_GPL(hid_disconnect);

int hid_hw_start(struct hid_device *hid, unsigned int mask)
{
    int ret = hid->ll_driver->start ? hid->ll_driver->start(hid) : 0;
    if (!ret && mask) {
        ret = hid_connect(hid, mask);
        if (ret && hid->ll_driver->stop)
            hid->ll_driver->stop(hid);
    }
    return ret;
}
EXPORT_SYMBOL_GPL(hid_hw_start);

void hid_hw_stop(struct hid_device *hid)
{
    hid_disconnect(hid);
    if (hid->ll_driver->stop)
        hid->ll_driver->stop(hid);
}
EXPORT_SYMBOL_GPL(hid_hw_stop);

bool hid_match_one_id(const struct hid_device *hid, const struct hid_device_id *id)
{
    return (id->bus == HID_BUS_ANY || hid->bus == id->bus) &&
           (id->group == HID_GROUP_ANY || hid->group == id->group) &&
           (id->vendor == (u32)HID_ANY_ID || hid->vendor == id->vendor) &&
           (id->product == (u32)HID_ANY_ID || hid->product == id->product);
}
EXPORT_SYMBOL_GPL(hid_match_one_id);

const struct hid_device_id *hid_match_id(const struct hid_device *hid, const struct hid_device_id *id)
{
    if (id)
        for (; id->bus || id->vendor || id->product; id++)
            if (hid_match_one_id(hid, id))
                return id;
    return NULL;
}
EXPORT_SYMBOL_GPL(hid_match_id);

static int hid_bus_match(struct device *dev, const struct device_driver *driver)
{
    struct hid_device *hid = to_hid_device(dev);
    const struct hid_driver *drv = to_hid_driver(driver);
    return hid_match_id(hid, drv->id_table) && (!drv->match || drv->match(hid, false));
}

static int hid_device_probe(struct device *dev)
{
    struct hid_device *hid = to_hid_device(dev);
    struct hid_driver *drv = to_hid_driver(dev->driver);
    const struct hid_device_id *id = hid_match_id(hid, drv->id_table);
    if (!id)
        return -ENODEV;
    down(&hid->driver_input_lock);
    hid->io_started = false;
    hid->driver = drv;
    hid->quirks = hid->initial_quirks;
    int ret = drv->probe ? drv->probe(hid, id) : (hid_parse(hid) ?: hid_hw_start(hid, HID_CONNECT_DEFAULT));
    if (ret) {
        hid_device_io_stop(hid);
        if (hid->claimed)
            hid_hw_stop(hid);
        hid_close_report(hid);
        hid->driver = NULL;
    }
    if (!hid->io_started)
        up(&hid->driver_input_lock);
    return ret;
}

static void hid_device_remove(struct device *dev)
{
    struct hid_device *hid = to_hid_device(dev);
    down(&hid->driver_input_lock);
    hid->io_started = false;
    if (hid->driver && hid->driver->remove)
        hid->driver->remove(hid);
    else
        hid_hw_stop(hid);
    hid_device_io_stop(hid);
    hid_close_report(hid);
    hid->driver = NULL;
    up(&hid->driver_input_lock);
}

static int hid_uevent(const struct device *dev, struct kobj_uevent_env *env)
{
    const struct hid_device *hid = to_hid_device(dev);
    return add_uevent_var(env, "HID_ID=%04X:%08X:%08X", hid->bus, hid->vendor, hid->product) ?:
           add_uevent_var(env, "HID_NAME=%s", hid->name) ?:
           add_uevent_var(env, "HID_PHYS=%s", hid->phys) ?:
           add_uevent_var(env, "HID_UNIQ=%s", hid->uniq) ?:
           add_uevent_var(env, "MODALIAS=hid:b%04Xg%04Xv%08Xp%08X",
                          hid->bus, hid->group, hid->vendor, hid->product);
}

static ssize_t modalias_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct hid_device *hid = to_hid_device(dev);
    return sysfs_emit(buf, "hid:b%04Xg%04Xv%08Xp%08X\n", hid->bus, hid->group,
                      hid->vendor, hid->product);
}
static DEVICE_ATTR_RO(modalias);

static ssize_t report_descriptor_read(struct file *file, struct kobject *kobj, struct bin_attribute *attr,
                                       char *buf, loff_t pos, size_t size)
{
    (void)file;
    (void)attr;
    struct hid_device *hid = to_hid_device(kobj_to_dev(kobj));
    if (pos < 0)
        return -EINVAL;
    down(&hid->driver_input_lock);
    const u8 *data = hid->rdesc ?: hid->dev_rdesc;
    unsigned int len = hid->rdesc ? hid->rsize : hid->dev_rsize;
    if ((u64)pos >= len)
        size = 0;
    else {
        if (size > len - (size_t)pos)
            size = len - pos;
        memcpy(buf, data + pos, size);
    }
    up(&hid->driver_input_lock);
    return size;
}
static BIN_ATTR_RO(report_descriptor, HID_MAX_DESCRIPTOR_SIZE);
static struct attribute *hid_attrs[] = { &dev_attr_modalias.attr, NULL };
static struct bin_attribute *hid_bin_attrs[] = { &bin_attr_report_descriptor, NULL };
static const struct attribute_group hid_group = { .attrs = hid_attrs, .bin_attrs = hid_bin_attrs };
static const struct attribute_group *hid_groups[] = { &hid_group, NULL };

const struct bus_type hid_bus_type = {
    .name = "hid",
    .dev_groups = hid_groups,
    .match = hid_bus_match,
    .probe = hid_device_probe,
    .remove = hid_device_remove,
    .uevent = hid_uevent,
};
EXPORT_SYMBOL_GPL(hid_bus_type);

static void hid_device_release(struct device *dev)
{
    struct hid_device *hid = to_hid_device(dev);
    hid_close_report(hid);
    kfree(hid->dev_rdesc);
    kfree(hid);
}

struct hid_device *hid_allocate_device(void)
{
    struct hid_device *hid = kzalloc(sizeof(*hid), GFP_KERNEL);
    if (!hid)
        return ERR_PTR(-ENOMEM);
    device_initialize(&hid->dev);
    hid->dev.bus = &hid_bus_type;
    hid->dev.release = hid_device_release;
    for (unsigned int i = 0; i < HID_REPORT_TYPES; i++)
        INIT_LIST_HEAD(&hid->report_enum[i].report_list);
    INIT_LIST_HEAD(&hid->inputs);
    sema_init(&hid->driver_input_lock, 1);
    mutex_init(&hid->ll_open_lock);
    return hid;
}
EXPORT_SYMBOL_GPL(hid_allocate_device);

int hid_add_device(struct hid_device *hid)
{
    static atomic_t id = ATOMIC_INIT(0);
    if (hid->status & HID_STAT_ADDED)
        return -EBUSY;
    if (!hid->ll_driver || !hid->ll_driver->parse || !hid->ll_driver->raw_request)
        return -EINVAL;
    int ret = hid->ll_driver->parse(hid);
    if (ret || !hid->dev_rdesc)
        return ret ?: -ENODEV;
    if (!hid->group)
        parse_descriptor(hid, hid->dev_rdesc, hid->dev_rsize, true);
    hid->initial_quirks = hid->quirks;
    ret = dev_set_name(&hid->dev, "%04X:%04X:%04X.%04X", hid->bus, hid->vendor, hid->product,
                       (unsigned int)atomic_inc_return(&id));
    if (!ret)
        ret = device_add(&hid->dev);
    if (!ret)
        hid->status |= HID_STAT_ADDED;
    return ret;
}
EXPORT_SYMBOL_GPL(hid_add_device);

void hid_destroy_device(struct hid_device *hid)
{
    if (hid->status & HID_STAT_ADDED) {
        hid->status &= ~HID_STAT_ADDED;
        device_del(&hid->dev);
    }
    put_device(&hid->dev);
}
EXPORT_SYMBOL_GPL(hid_destroy_device);

int __hid_register_driver(struct hid_driver *drv, struct module *owner, const char *mod_name)
{
    drv->driver.name = drv->name;
    drv->driver.owner = owner;
    drv->driver.mod_name = mod_name;
    drv->driver.bus = &hid_bus_type;
    INIT_LIST_HEAD(&drv->dyn_list);
    spin_lock_init(&drv->dyn_lock);
    return driver_register(&drv->driver);
}
EXPORT_SYMBOL_GPL(__hid_register_driver);

void hid_unregister_driver(struct hid_driver *drv)
{
    driver_unregister(&drv->driver);
}
EXPORT_SYMBOL_GPL(hid_unregister_driver);

static int __init hid_init(void)
{
    int ret = bus_register(&hid_bus_type);
    if (ret)
        return ret;
    ret = hidraw_init();
    if (ret)
        bus_unregister(&hid_bus_type);
    return ret;
}
subsys_initcall(hid_init);

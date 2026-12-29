/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/input.h>
#include <reliefnt/netlink.h>

#define INPUT_CLASS "/sys/class/input"
#define INPUT_DEVICES "/sys/devices/virtual/input"

enum input_attribute {
    INPUT_NAME,
    INPUT_PHYS,
    INPUT_UNIQ,
    INPUT_PROPERTIES,
    INPUT_MODALIAS,
    INPUT_UEVENT,
    INPUT_BUS,
    INPUT_VENDOR,
    INPUT_PRODUCT,
    INPUT_VERSION,
    EVENT_DEV,
    EVENT_UEVENT,
    INPUT_CAPABILITY_BASE,
};

static const struct input_capability {
    const char *name;
    const char *property;
    unsigned int type;
    char alias_prefix;
} input_capabilities[] = {
    { "ev",  "EV=",  EV_SYN, 'e' },
    { "key", "KEY=", EV_KEY, 'k' },
    { "rel", "REL=", EV_REL, 'r' },
    { "abs", "ABS=", EV_ABS, 'a' },
    { "msc", "MSC=", EV_MSC, 'm' },
    { "led", "LED=", EV_LED, 'l' },
    { "snd", "SND=", EV_SND, 's' },
    { "ff",  "FF=",  EV_FF,  'f' },
    { "sw",  "SW=",  EV_SW,  'w' },
};

/** @copydoc sysfs_input_key */
bool sysfs_input_key(const char *path)
{
    return (!__builtin_strncmp(path, INPUT_CLASS, sizeof(INPUT_CLASS) - 1) &&
            (path[sizeof(INPUT_CLASS) - 1] == '/' || !path[sizeof(INPUT_CLASS) - 1])) ||
           (!__builtin_strncmp(path, INPUT_DEVICES, sizeof(INPUT_DEVICES) - 1) &&
            (path[sizeof(INPUT_DEVICES) - 1] == '/' || !path[sizeof(INPUT_DEVICES) - 1])) ||
           !__builtin_strncmp(path, "/sys/dev/char/13:", sizeof("/sys/dev/char/13:") - 1);
}

/** @brief Format a bounded intrinsic path or relative input device link.
 * @param path Writable path buffer. @param prefix Path before a numeric suffix.
 * @param index Numeric suffix. @param suffix Path after index.
 */
static void input_path(char path[RELIEFOS_FS_PATH_LEN], const char *prefix,
                       unsigned int index, const char *suffix)
{
    struct text_stream stream = {.buffer = path, .capacity = RELIEFOS_FS_PATH_LEN - 1};
    text_string(&stream, prefix);
    text_unsigned(&stream, index);
    text_string(&stream, suffix);
    path[stream.written] = 0;
}

/** @brief Publish both the input class parent and the numbered evdev handler.
 * @param kind Normalized input device kind. @param visit Synchronous consumer.
 * @param context Consumer data. @return First nonzero result, or zero.
 */
static int input_walk_device(uint32_t kind, sys_visit visit, void *context)
{
    static const struct input_sysfs_entry {
        const char *path;
        enum attribute type;
        enum input_attribute attribute;
        const char *target;
    } parent[] = {
        { "", A_DIR, 0, NULL },
        { "/subsystem", A_LINK, 0, "../../../../class/input" },
        { "/name", A_INPUT, INPUT_NAME, NULL },
        { "/phys", A_INPUT, INPUT_PHYS, NULL },
        { "/uniq", A_INPUT, INPUT_UNIQ, NULL },
        { "/properties", A_INPUT, INPUT_PROPERTIES, NULL },
        { "/modalias", A_INPUT, INPUT_MODALIAS, NULL },
        { "/uevent", A_INPUT, INPUT_UEVENT, NULL },
        { "/id", A_DIR, 0, NULL },
        { "/id/bustype", A_INPUT, INPUT_BUS, NULL },
        { "/id/vendor", A_INPUT, INPUT_VENDOR, NULL },
        { "/id/product", A_INPUT, INPUT_PRODUCT, NULL },
        { "/id/version", A_INPUT, INPUT_VERSION, NULL },
        { "/capabilities", A_DIR, 0, NULL },
    };
    static const struct input_sysfs_entry handler[] = {
        { "", A_DIR, 0, NULL },
        { "/subsystem", A_LINK, 0, "../../../../../class/input" },
        { "/device", A_LINK, 0, ".." },
        { "/dev", A_INPUT, EVENT_DEV, NULL },
        { "/uevent", A_INPUT, EVENT_UEVENT, NULL },
    };
    unsigned int index = storage_evdev_index(kind);
    char path[RELIEFOS_FS_PATH_LEN], base[RELIEFOS_FS_PATH_LEN], target[RELIEFOS_FS_PATH_LEN];
    struct sys_node node = {.path = path, .index = kind};
    int rc;

    for (unsigned int i = 0; i < sizeof(parent) / sizeof(parent[0]); ++i) {
        node.attr = parent[i].type;
        node.target = parent[i].target;
        node.value = parent[i].attribute;
        input_path(path, INPUT_DEVICES "/input", index, parent[i].path);
        if ((rc = visit(&node, context))) return rc;
    }

    input_path(base, INPUT_DEVICES "/input", index, "/capabilities/");
    size_t length = __builtin_strlen(base);
    __builtin_memcpy(path, base, length);
    node.attr = A_INPUT;
    for (unsigned int i = 0; i < sizeof(input_capabilities) / sizeof(input_capabilities[0]); ++i) {
        const char *name = input_capabilities[i].name;
        __builtin_memcpy(path + length, name, __builtin_strlen(name) + 1);
        node.value = INPUT_CAPABILITY_BASE + input_capabilities[i].type;
        if ((rc = visit(&node, context))) return rc;
    }

    input_path(base, INPUT_DEVICES "/input", index, "/event");
    for (unsigned int i = 0; i < sizeof(handler) / sizeof(handler[0]); ++i) {
        node.attr = handler[i].type;
        node.target = handler[i].target;
        node.value = handler[i].attribute;
        input_path(path, base, index, handler[i].path);
        if ((rc = visit(&node, context))) return rc;
    }

    node.attr = A_LINK;
    node.target = target;
    input_path(target, "../../devices/virtual/input/input", index, "");
    input_path(path, INPUT_CLASS "/input", index, "");
    if ((rc = visit(&node, context))) return rc;

    input_path(base, "../../devices/virtual/input/input", index, "/event");
    input_path(target, base, index, "");
    input_path(path, INPUT_CLASS "/event", index, "");
    if ((rc = visit(&node, context))) return rc;
    input_path(base, "/sys/dev/char/", STORAGE_EVDEV_MAJOR, ":");
    input_path(path, base, STORAGE_EVDEV_FIRST_MINOR + index, "");
    return visit(&node, context);
}

/** @copydoc sysfs_input_walk */
int sysfs_input_walk(sys_visit visit, void *context)
{
    static const uint32_t kinds[] = {
        STORAGE_DEV_KIND_KEYBOARD, STORAGE_DEV_KIND_MOUSE, STORAGE_DEV_KIND_MOUSE_ABSOLUTE,
        STORAGE_DEV_KIND_TOUCHPAD,
    };
    const struct sys_node class = {.path = INPUT_CLASS, .attr = A_DIR};
    const struct sys_node devices = {.path = INPUT_DEVICES, .attr = A_DIR};
    int rc = visit(&class, context);
    if (rc) return rc;
    rc = visit(&devices, context);
    if (rc) return rc;
    for (unsigned int i = 0; i < STORAGE_EVDEV_COUNT; ++i) {
        uint32_t kind = i < STORAGE_EVDEV_FIXED ? kinds[i] :
                        STORAGE_DEV_KIND_INPUT_BASE + i - STORAGE_EVDEV_FIXED;
        if (input_evdev_present(kind) && (rc = input_walk_device(kind, visit, context)))
            return rc;
    }
    return 0;
}

/** @brief Stream a hexadecimal value, padding only to the given minimum width.
 * @param stream Destination range. @param value Value to encode.
 * @param digits Minimum digit count. @param upper Use upper-case hex digits.
 */
static void input_hex(struct text_stream *stream, uint64_t value, unsigned int digits,
                      bool upper)
{
    const char *hex = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char output[16];
    unsigned int used = 0;
    do {
        output[used++] = hex[value & 15];
        value >>= 4;
    } while (value || used < digits);
    while (used) text_bytes(stream, &output[--used], 1);
}

/** @brief Stream the native sysfs ordering of an evdev capability bitmap.
 * @param stream Destination range. @param kind Endpoint kind.
 * @param type EVIOCGBIT selector, zero for the event types themselves.
 */
static void input_bitmap(struct text_stream *stream, uint32_t kind, unsigned int type)
{
    unsigned long words[KEY_CNT / (sizeof(unsigned long) * 8)];
    input_evdev_capabilities(kind, type, words, sizeof(words));
    unsigned int i = sizeof(words) / sizeof(words[0]) - 1;
    while (i && !words[i]) --i;
    for (;;) {
        input_hex(stream, words[i], 1, false);
        if (!i) break;
        text_string(stream, " ");
        --i;
    }
}

/** @brief Stream a Linux input modalias from the queried endpoint capabilities.
 * @param stream Destination range. @param kind Endpoint kind.
 * @param id Borrowed evdev identity.
 */
static void input_modalias(struct text_stream *stream, uint32_t kind, const struct input_id *id)
{
    text_string(stream, "input:b");
    input_hex(stream, id->bustype, 4, true);
    text_string(stream, "v");
    input_hex(stream, id->vendor, 4, true);
    text_string(stream, "p");
    input_hex(stream, id->product, 4, true);
    text_string(stream, "e");
    input_hex(stream, id->version, 4, true);
    text_string(stream, "-");
    for (unsigned int i = 0; i < sizeof(input_capabilities) / sizeof(input_capabilities[0]); ++i) {
        uint8_t bits[KEY_CNT / 8];
        const struct input_capability *cap = &input_capabilities[i];
        text_bytes(stream, &cap->alias_prefix, 1);
        input_evdev_capabilities(kind, cap->type, bits, sizeof(bits));
        /* The modalias uses keys starting at KEY_MIN_INTERESTING (0x71). */
        for (unsigned int code = cap->type == EV_KEY ? 0x71 : 0; code < KEY_CNT; ++code) {
            if (bits[code / 8] & (1u << (code % 8))) {
                input_hex(stream, code, 1, true);
                text_string(stream, ",");
            }
        }
    }
}

/** @brief Stream the kernel properties for an input class device.
 * @param stream Destination range. @param kind Endpoint kind.
 * @param identity Borrowed evdev identity.
 */
static void input_uevent(struct text_stream *stream, uint32_t kind,
                         const struct input_dev *identity)
{
    const struct input_id *id = &identity->id;
    text_string(stream, "PRODUCT=");
    input_hex(stream, id->bustype, 1, false);
    text_string(stream, "/");
    input_hex(stream, id->vendor, 1, false);
    text_string(stream, "/");
    input_hex(stream, id->product, 1, false);
    text_string(stream, "/");
    input_hex(stream, id->version, 1, false);
    text_string(stream, "\nNAME=\"");
    text_string(stream, identity->name);
    text_string(stream, "\"\nPHYS=\"");
    if (identity->phys) text_string(stream, identity->phys);
    text_string(stream, "\"\nPROP=");
    input_hex(stream, input_evdev_properties(kind), 1, false);
    text_string(stream, "\n");
    uint32_t events;
    input_evdev_capabilities(kind, EV_SYN, &events, sizeof(events));
    for (unsigned int i = 0; i < sizeof(input_capabilities) / sizeof(input_capabilities[0]); ++i) {
        const struct input_capability *cap = &input_capabilities[i];
        if (!(events & (1u << cap->type))) continue;
        text_string(stream, cap->property);
        input_bitmap(stream, kind, cap->type);
        text_string(stream, "\n");
    }
    text_string(stream, "MODALIAS=");
    input_modalias(stream, kind, id);
}

/** @copydoc sysfs_input_value */
void sysfs_input_value(const struct sys_node *node, struct text_stream *stream)
{
    const struct input_dev *identity = input_evdev_identity(node->index);
    unsigned int index = storage_evdev_index(node->index);
    if (!identity && node->value != EVENT_UEVENT) return;
    switch (node->value) {
    case INPUT_NAME: text_string(stream, identity->name); break;
    case INPUT_PHYS: if (identity->phys) text_string(stream, identity->phys); break;
    case INPUT_UNIQ: if (identity->uniq) text_string(stream, identity->uniq); break;
    case INPUT_PROPERTIES: input_hex(stream, input_evdev_properties(node->index), 1, false); break;
    case INPUT_MODALIAS: input_modalias(stream, node->index, &identity->id); break;
    case INPUT_UEVENT: input_uevent(stream, node->index, identity); break;
    case INPUT_BUS: input_hex(stream, identity->id.bustype, 4, false); break;
    case INPUT_VENDOR: input_hex(stream, identity->id.vendor, 4, false); break;
    case INPUT_PRODUCT: input_hex(stream, identity->id.product, 4, false); break;
    case INPUT_VERSION: input_hex(stream, identity->id.version, 4, false); break;
    case EVENT_DEV:
        text_unsigned(stream, STORAGE_EVDEV_MAJOR);
        text_string(stream, ":");
        text_unsigned(stream, STORAGE_EVDEV_FIRST_MINOR + index);
        break;
    case EVENT_UEVENT:
        text_string(stream, "MAJOR=");
        text_unsigned(stream, STORAGE_EVDEV_MAJOR);
        text_string(stream, "\nMINOR=");
        text_unsigned(stream, STORAGE_EVDEV_FIRST_MINOR + index);
        text_string(stream, "\nDEVNAME=input/event");
        text_unsigned(stream, index);
        break;
    default:
        input_bitmap(stream, node->index, (unsigned int)node->value - INPUT_CAPABILITY_BASE);
        break;
    }
    text_string(stream, "\n");
}

/** @brief Publish an input minor change after its admission state changes. */
static void sysfs_input_event(uint32_t kind, const char *action)
{
    char base[RELIEFOS_FS_PATH_LEN], path[RELIEFOS_FS_PATH_LEN], properties[80];
    const unsigned index = storage_evdev_index(kind);
    input_path(base, "/devices/virtual/input/input", index, "/event");
    input_path(path, base, index, "");
    struct text_stream stream = {.buffer = properties, .capacity = sizeof(properties)};
    const struct sys_node node = {.index = kind, .value = EVENT_UEVENT};
    sysfs_input_value(&node, &stream);
    for (size_t i = 0; i < stream.written; ++i)
        if (properties[i] == '\n') properties[i] = 0;
    netlink_uevent_device(action, path, "input", properties, stream.written);
}

void sysfs_input_add_event(uint32_t kind)
{
    sysfs_input_event(kind, "add");
}

void sysfs_input_remove_event(uint32_t kind)
{
    sysfs_input_event(kind, "remove");
}

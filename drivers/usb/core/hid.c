/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/usb_hid.h>
#include <reliefnt/input.h>
#include <reliefnt/framebuffer.h>
#include <reliefnt/export.h>

static uint8_t usb_hid_usage_to_keycode(uint8_t usage)
{
    static const uint8_t letters[26] = {
        0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24,
        0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14,
        0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c,
    };
    if (usage >= 0x04u && usage <= 0x1du) {
        return letters[usage - 0x04u];
    }
    if (usage >= 0x1eu && usage <= 0x27u) {
        static const uint8_t digits[10] = {0x02, 0x03, 0x04, 0x05, 0x06,
                                           0x07, 0x08, 0x09, 0x0a, 0x0b};
        return digits[usage - 0x1eu];
    }
    if (usage >= 0x53u && usage <= 0x63u)
        return (uint8_t)(INPUT_KEY_NUMLOCK + usage - 0x53u);
    switch (usage) {
    case 0x28: return 0x1cu;
    case 0x29: return 0x01u;
    case 0x2a: return 0x0eu;
    case 0x2b: return 0x0fu;
    case 0x2c: return 0x39u;
    case 0x2d: return 0x0cu;
    case 0x2e: return 0x0du;
    case 0x2f: return 0x1au;
    case 0x30: return 0x1bu;
    case 0x31: return 0x2bu;
    case 0x33: return 0x27u;
    case 0x34: return 0x28u;
    case 0x35: return 0x29u;
    case 0x36: return 0x33u;
    case 0x37: return 0x34u;
    case 0x38: return 0x35u;
    case 0x39: return 0x3au;
    case 0x3a: return 0x3bu;
    case 0x3b: return 0x3cu;
    case 0x3c: return 0x3du;
    case 0x3d: return 0x3eu;
    case 0x3e: return 0x3fu;
    case 0x3f: return 0x40u;
    case 0x40: return 0x41u;
    case 0x41: return 0x42u;
    case 0x42: return 0x43u;
    case 0x43: return 0x44u;
    case 0x44: return 0x57u;
    case 0x45: return 0x58u;
    case 0x49: return 0x52u;
    case 0x4a: return 0x47u;
    case 0x4b: return 0x49u;
    case 0x4c: return 0x53u;
    case 0x4d: return 0x4fu;
    case 0x4e: return 0x51u;
    case 0x4f: return 0x4du;
    case 0x50: return 0x4bu;
    case 0x51: return 0x50u;
    case 0x52: return 0x48u;
    default: return 0;
    }
}

static uint8_t usb_hid_modifier_keycode(uint8_t bit)
{
    static const uint8_t codes[8] = {29u, 42u, 56u, 112u, 116u, 54u, 115u, 113u};
    return bit < 8u ? codes[bit] : 0;
}

static int usb_hid_contains(const uint8_t keys[6], uint8_t usage)
{
    for (uint32_t i = 0; i < 6; ++i) {
        if (keys[i] == usage) {
            return 1;
        }
    }
    return 0;
}

/** @brief Diff a complete, non-rollover keyboard report against held state. */
void usb_hid_boot_keyboard(struct usb_hid_state *device,
                                    const uint8_t *report, uint32_t length)
{
    uint8_t modifier;
    uint8_t keys[6] = {0};
    if (!device || !report || length < 8) {
        return;
    }
    /* ErrorRollOver, POSTFail and ErrorUndefined do not release held keys. */
    for (unsigned i = 2; i < 8; ++i)
        if (report[i] >= 1 && report[i] <= 3) return;
    modifier = report[0];
    for (uint32_t i = 0; i < 6 && i + 2u < length; ++i) {
        keys[i] = report[i + 2u];
    }
    for (uint8_t bit = 0; bit < 8; ++bit) {
        uint8_t old_state = (uint8_t)((device->modifier >> bit) & 1u);
        uint8_t new_state = (uint8_t)((modifier >> bit) & 1u);
        if (old_state != new_state) {
            input_handle_scancode(usb_hid_modifier_keycode(bit), new_state);
        }
    }
    for (uint32_t i = 0; i < 6; ++i) {
        if (device->keys[i] && !usb_hid_contains(keys, device->keys[i])) {
            uint8_t code = usb_hid_usage_to_keycode(device->keys[i]);
            if (code) {
                input_handle_scancode(code, 0);
            }
        }
    }
    for (uint32_t i = 0; i < 6; ++i) {
        if (keys[i] && !usb_hid_contains(device->keys, keys[i])) {
            bool duplicate = false;
            for (unsigned old = 0; old < i; ++old) if (keys[old] == keys[i]) duplicate = true;
            if (duplicate) continue;
            uint8_t code = usb_hid_usage_to_keycode(keys[i]);
            if (code) {
                input_handle_scancode(code, 1);
            }
        }
    }
    device->modifier = modifier;
    __builtin_memcpy(device->keys, keys, sizeof(device->keys));
}

/* HID 1.11 short items. Input offsets are independent of Feature/Output
 * items and tracked per report ID, including fields in other collections. */
struct mouse_globals {
    uint32_t page, bits, count;
    int32_t minimum;
    uint8_t id;
};

static uint32_t mouse_usage(const struct mouse_globals *g, uint32_t value, unsigned bytes)
{
    return bytes == 4 ? value : g->page << 16 | value;
}

bool usb_hid_mouse_parse(struct usb_hid_state *state, const uint8_t *descriptor,
                          uint32_t length, uint16_t packet_size)
{
    if (!state || !descriptor || length > USB_HID_MAX_REPORT_DESCRIPTOR || !packet_size)
        return false;
    struct mouse_globals g = {0}, globals[4];
    unsigned saved = 0, depth = 0, mouse_depth = 0, layout_count = 0;
    bool ids = false;
    uint16_t offsets[256] = {0};
    struct usb_hid_mouse_layout layouts[USB_HID_MOUSE_REPORTS] = {0};
    uint32_t usages[16], usage_min = 0, usage_max = 0;
    unsigned usage_count = 0;
    bool range = false;
    for (uint32_t at = 0; at < length;) {
        uint8_t prefix = descriptor[at++];
        if (prefix == 0xfe) {
            if (length - at < 2 || descriptor[at] > length - at - 2) return false;
            at += 2u + descriptor[at];
            continue;
        }
        unsigned bytes = (prefix & 3) == 3 ? 4 : prefix & 3;
        if (bytes > length - at) return false;
        uint32_t value = 0;
        for (unsigned i = 0; i < bytes; ++i) value |= (uint32_t)descriptor[at++] << (8 * i);
        switch (prefix & 0xfcu) {
        case 0x04: g.page = value & 0xffff; break;
        case 0x14:
            if (bytes && bytes < 4 && (value & (1u << (bytes * 8 - 1))))
                value |= UINT32_MAX << (bytes * 8);
            g.minimum = (int32_t)value;
            break;
        case 0x74: g.bits = value; break;
        case 0x84:
            if (!value || value > 255) return false;
            g.id = value;
            ids = true;
            break;
        case 0x94: g.count = value; break;
        case 0xa4:
            if (saved == sizeof(globals) / sizeof(globals[0])) return false;
            globals[saved++] = g;
            break;
        case 0xb4:
            if (!saved) return false;
            g = globals[--saved];
            break;
        case 0x08:
            if (usage_count < sizeof(usages) / sizeof(usages[0]))
                usages[usage_count++] = mouse_usage(&g, value, bytes);
            break;
        case 0x18: usage_min = mouse_usage(&g, value, bytes); range = true; break;
        case 0x28: usage_max = mouse_usage(&g, value, bytes); break;
        case 0xa0:
            ++depth;
            if (!mouse_depth && value == 1 && usage_count && usages[0] == 0x10002)
                mouse_depth = depth;
            break;
        case 0xc0:
            if (!depth) return false;
            if (depth == mouse_depth) mouse_depth = 0;
            --depth;
            break;
        case 0x80: {
            uint32_t end = offsets[g.id];
            if (g.count > 4096 || g.bits > 4096 || g.count * g.bits > 8192 - end)
                return false;
            offsets[g.id] = end + g.count * g.bits;
            if (!mouse_depth || (value & 3) != 2 || !g.bits || g.bits > 32) break;
            struct usb_hid_mouse_layout *layout = NULL;
            for (unsigned i = 0; i < layout_count; ++i)
                if (layouts[i].id == g.id) layout = &layouts[i];
            if (!layout && layout_count < USB_HID_MOUSE_REPORTS) {
                layout = &layouts[layout_count++];
                layout->id = g.id;
            }
            if (!layout) break;
            for (unsigned i = 0; i < g.count; ++i) {
                uint32_t u = i < usage_count ? usages[i] :
                             range && usage_min <= usage_max && i <= usage_max - usage_min ?
                             usage_min + i : 0;
                struct usb_hid_mouse_field *field = NULL;
                if (u >= 0x90001 && u <= 0x90003) field = &layout->buttons[u - 0x90001];
                if (value & 4) {
                    if (u == 0x10030) field = &layout->x;
                    if (u == 0x10031) field = &layout->y;
                    if (u == 0x10038) field = &layout->wheel;
                }
                if (field) *field = (struct usb_hid_mouse_field){
                    .offset = end + i * g.bits, .bits = g.bits, .signed_value = g.minimum < 0};
            }
            break;
        }
        default: break;
        }
        if (!(prefix & 0x0c)) {
            usage_count = 0;
            range = false;
            usage_min = usage_max = 0;
        }
    }
    if (depth || saved || (ids && offsets[0])) return false;
    unsigned usable = 0;
    bool pointer = false;
    for (unsigned i = 0; i < layout_count; ++i) {
        struct usb_hid_mouse_layout *layout = &layouts[i];
        layout->bytes = (offsets[layout->id] + 7u) / 8u;
        if (layout->bytes + ids > packet_size) continue;
        if (layout->x.bits != 0 && layout->y.bits != 0) pointer = true;
        if (layout->x.bits || layout->y.bits || layout->wheel.bits ||
            layout->buttons[0].bits || layout->buttons[1].bits || layout->buttons[2].bits)
            layouts[usable++] = *layout;
    }
    if (!pointer) return false;
    __builtin_memcpy(state->mouse, layouts, usable * sizeof(layouts[0]));
    state->mouse_layout_count = usable;
    state->has_report_ids = ids;
    return true;
}

static bool mouse_bits(const uint8_t *report, uint32_t length,
                       struct usb_hid_mouse_field field, int32_t *value)
{
    if ((field.offset + field.bits + 7u) / 8u > length) return false;
    uint32_t bits = 0;
    for (unsigned i = 0; i < field.bits; ++i) {
        unsigned at = field.offset + i;
        bits |= (uint32_t)(report[at / 8u] >> (at % 8u) & 1u) << i;
    }
    if (field.signed_value && field.bits && field.bits < 32 && (bits & (1u << (field.bits - 1))))
        bits |= UINT32_MAX << field.bits;
    *value = field.signed_value || bits <= INT32_MAX ? (int32_t)bits : INT32_MAX;
    return true;
}

static void mouse_publish(struct usb_hid_state *state, int32_t dx, int32_t dy,
                           int32_t wheel, uint8_t buttons)
{
    const struct framebuffer *fb = framebuffer_get();
    if (fb->available && fb->width && fb->height) {
        int64_t x = (int64_t)state->x + dx, y = (int64_t)state->y + dy;
        state->x = x < 0 ? 0 : (uint64_t)x >= fb->width ? fb->width - 1 : x;
        state->y = y < 0 ? 0 : (uint64_t)y >= fb->height ? fb->height - 1 : y;
    }
    if (dx || dy || buttons != state->buttons)
        input_push_mouse(state->x, state->y, dx, dy, buttons);
    state->buttons = buttons;
    if (wheel) input_push_mouse_wheel(state->x, state->y, wheel, buttons);
}

void usb_hid_mouse(struct usb_hid_state *state, const uint8_t *report, uint32_t length)
{
    if (!state || !report || !length) return;
    if (!state->mouse_layout_count) {
        if (length >= 3)
            mouse_publish(state, (int8_t)report[1], (int8_t)report[2], 0, report[0] & 7u);
        return;
    }
    uint8_t id = 0;
    if (state->has_report_ids) {
        id = *report++;
        --length;
    }
    for (unsigned i = 0; i < state->mouse_layout_count; ++i) {
        const struct usb_hid_mouse_layout *layout = &state->mouse[i];
        if (layout->id != id) continue;
        if (length < layout->bytes) return;
        int32_t dx, dy, wheel;
        if (!mouse_bits(report, length, layout->x, &dx) ||
            !mouse_bits(report, length, layout->y, &dy) ||
            !mouse_bits(report, length, layout->wheel, &wheel)) return;
        uint8_t buttons = state->buttons;
        for (unsigned button = 0; button < 3; ++button) {
            int32_t pressed;
            if (!layout->buttons[button].bits) continue;
            if (!mouse_bits(report, length, layout->buttons[button], &pressed)) return;
            if (pressed) buttons |= 1u << button;
            else buttons &= ~(1u << button);
        }
        mouse_publish(state, dx, dy, wheel, buttons);
        return;
    }
}

/** @brief Release held physical input before retiring its USB interface. */
void usb_hid_boot_release(struct usb_hid_state *state)
{
    if (!state) return;
    const uint8_t zero[8] = {0};
    usb_hid_boot_keyboard(state, zero, sizeof(zero));
    if (state->buttons) {
        state->buttons = 0;
        input_push_mouse(state->x, state->y, 0, 0, 0);
    }
}
EXPORT_SYMBOL(usb_hid_boot_keyboard);
EXPORT_SYMBOL(usb_hid_mouse);
EXPORT_SYMBOL(usb_hid_mouse_parse);
EXPORT_SYMBOL(usb_hid_boot_release);

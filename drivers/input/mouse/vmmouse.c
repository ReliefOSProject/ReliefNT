/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/vmware.h>
#include <linux/errno.h>
#include <linux/sprintf.h>
#include "psmouse.h"
#include "vmmouse.h"

#define VMWARE_CMD_ABSPOINTER_DATA 39u
#define VMWARE_CMD_ABSPOINTER_STATUS 40u
#define VMWARE_CMD_ABSPOINTER_COMMAND 41u
#define VMWARE_CMD_ABSPOINTER_RESTRICT 86u

#define VMMOUSE_CMD_ENABLE 0x45414552u
#define VMMOUSE_CMD_DISABLE 0x000000f5u
#define VMMOUSE_CMD_REQUEST_ABSOLUTE 0x53424152u

#define VMMOUSE_VERSION_ID 0x3442554au
#define VMMOUSE_ERROR 0xffff0000u
#define VMMOUSE_RELATIVE_PACKET 0x00010000u
#define VMMOUSE_LEFT_BUTTON 0x20u
#define VMMOUSE_RIGHT_BUTTON 0x10u
#define VMMOUSE_MIDDLE_BUTTON 0x08u
#define VMMOUSE_RESTRICT_CPL0 0x01u

struct vmmouse_data {
    struct input_dev *abs_dev;
    char phys[48];
};

static void vmmouse_report_button(struct input_dev *absolute, struct input_dev *relative,
                                   struct input_dev *source, unsigned int key, bool pressed)
{
    /* A button stays on the device that saw its press across mode changes. */
    if (test_bit(key, absolute->key)) source = absolute;
    else if (test_bit(key, relative->key)) source = relative;
    input_report_key(source, key, pressed);
}

static psmouse_ret_t vmmouse_process_byte(struct psmouse *psmouse)
{
    struct vmmouse_data *priv = psmouse->private;
    struct input_dev *abs = priv->abs_dev, *rel = psmouse->dev;
    for (unsigned int i = 0; i < 255; ++i) {
        u32 status = vmware_hypercall1(VMWARE_CMD_ABSPOINTER_STATUS, 0);
        if ((status & VMMOUSE_ERROR) == VMMOUSE_ERROR || (status & 3)) return PSMOUSE_BAD_DATA;
        if (!(status & 0xffff)) return PSMOUSE_FULL_PACKET;
        u32 x, y, wheel;
        status = vmware_hypercall4(VMWARE_CMD_ABSPOINTER_DATA, 4, &x, &y, &wheel);
        bool relative = status & VMMOUSE_RELATIVE_PACKET;
        struct input_dev *source = relative ? rel : abs;
        if (relative) {
            input_report_rel(rel, REL_X, (s32)x);
            input_report_rel(rel, REL_Y, (s32)(0U - y));
        } else {
            input_report_abs(abs, ABS_X, x);
            input_report_abs(abs, ABS_Y, y);
        }
        input_report_rel(rel, REL_WHEEL, -(s8)wheel);
        vmmouse_report_button(abs, rel, source, BTN_LEFT, status & VMMOUSE_LEFT_BUTTON);
        vmmouse_report_button(abs, rel, source, BTN_RIGHT, status & VMMOUSE_RIGHT_BUTTON);
        vmmouse_report_button(abs, rel, source, BTN_MIDDLE, status & VMMOUSE_MIDDLE_BUTTON);
        input_sync(abs);
        input_sync(rel);
    }
    return PSMOUSE_BAD_DATA;
}

static void vmmouse_disable(void)
{
    vmware_hypercall1(VMWARE_CMD_ABSPOINTER_COMMAND, VMMOUSE_CMD_DISABLE);
}

static void vmmouse_disconnect(struct psmouse *psmouse)
{
    struct vmmouse_data *priv = psmouse->private;
    vmmouse_disable();
    input_unregister_device(priv->abs_dev);
    psmouse->private = NULL;
}

int vmmouse_detect(struct psmouse *psmouse, bool set_properties)
{
    u32 magic, type;
    u32 version = vmware_hypercall3(VMWARE_CMD_GETVERSION, 0, &magic, &type);
    if (magic != VMWARE_HYPERVISOR_MAGIC || version == UINT32_MAX) return -ENODEV;
    if (set_properties) psmouse->model = version;
    return 0;
}

int vmmouse_init(struct psmouse *psmouse)
{
    struct serio *port = psmouse->ps2dev.serio;
    struct vmmouse_data *priv = devm_kzalloc(&port->dev, sizeof(*priv), GFP_KERNEL);
    if (!priv) return -ENOMEM;
    struct input_dev *abs = devm_input_allocate_device(&port->dev);
    if (!abs) return -ENOMEM;
    vmware_hypercall1(VMWARE_CMD_ABSPOINTER_COMMAND, VMMOUSE_CMD_ENABLE);
    u32 status = vmware_hypercall1(VMWARE_CMD_ABSPOINTER_STATUS, 0);
    if (!(status & 0xffff) || vmware_hypercall1(VMWARE_CMD_ABSPOINTER_DATA, 1) != VMMOUSE_VERSION_ID) {
        vmmouse_disable();
        input_free_device(abs);
        return -ENODEV;
    }
    vmware_hypercall1(VMWARE_CMD_ABSPOINTER_RESTRICT, VMMOUSE_RESTRICT_CPL0);
    vmware_hypercall1(VMWARE_CMD_ABSPOINTER_COMMAND, VMMOUSE_CMD_REQUEST_ABSOLUTE);
    snprintf(priv->phys, sizeof(priv->phys), "%s/input1", port->phys);
    abs->phys = priv->phys;
    abs->name = "VirtualPS/2 VMware VMMouse";
    abs->id = (struct input_id){BUS_I8042, 2, PSMOUSE_VMMOUSE, psmouse->model};
    input_set_capability(abs, EV_KEY, BTN_LEFT);
    input_set_capability(abs, EV_KEY, BTN_RIGHT);
    input_set_capability(abs, EV_KEY, BTN_MIDDLE);
    input_set_abs_params(abs, ABS_X, 0, 65535, 0, 0);
    input_set_abs_params(abs, ABS_Y, 0, 65535, 0, 0);
    int err = input_register_device(abs);
    if (err) {
        vmmouse_disable();
        input_free_device(abs);
        return err;
    }
    priv->abs_dev = abs;
    psmouse->private = priv;
    psmouse->protocol_handler = vmmouse_process_byte;
    psmouse->disconnect = vmmouse_disconnect;
    input_set_capability(psmouse->dev, EV_REL, REL_WHEEL);
    return 0;
}

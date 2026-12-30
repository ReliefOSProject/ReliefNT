/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/sprintf.h>
#include "psmouse.h"
#include "vmmouse.h"

static bool vmmouse = true;
module_param(vmmouse, bool, 0400);
MODULE_PARM_DESC(vmmouse, "Use VMware absolute pointer integration when available");

void psmouse_report_standard_buttons(struct input_dev *dev, u8 buttons)
{
    input_report_key(dev, BTN_LEFT, buttons & 1);
    input_report_key(dev, BTN_RIGHT, buttons & 2);
    input_report_key(dev, BTN_MIDDLE, buttons & 4);
}

void psmouse_report_standard_motion(struct input_dev *dev, u8 *packet)
{
    int dx = packet[1] ? (int)packet[1] - ((packet[0] & 0x10) << 4) : 0;
    int dy = packet[2] ? (int)packet[2] - ((packet[0] & 0x20) << 3) : 0;
    input_report_rel(dev, REL_X, dx);
    input_report_rel(dev, REL_Y, -dy);
}

void psmouse_report_standard_packet(struct input_dev *dev, u8 *packet)
{
    psmouse_report_standard_buttons(dev, packet[0]);
    psmouse_report_standard_motion(dev, packet);
}

static psmouse_ret_t psmouse_process_byte(struct psmouse *psmouse)
{
    u8 *packet = psmouse->packet;
    if (!(packet[0] & 8)) return PSMOUSE_BAD_DATA;
    if (psmouse->pktcnt < psmouse->pktsize) return PSMOUSE_GOOD_DATA;
    if (psmouse->dev->id.product == PSMOUSE_IMEX) {
        int wheel = (packet[3] & 7) - (packet[3] & 8);
        input_report_rel(psmouse->dev, REL_WHEEL, -wheel);
        input_report_key(psmouse->dev, BTN_SIDE, packet[3] & 0x10);
        input_report_key(psmouse->dev, BTN_EXTRA, packet[3] & 0x20);
    } else if (psmouse->dev->id.product == PSMOUSE_IMPS) {
        input_report_rel(psmouse->dev, REL_WHEEL, -(s8)packet[3]);
    }
    psmouse_report_standard_packet(psmouse->dev, packet);
    input_sync(psmouse->dev);
    return PSMOUSE_FULL_PACKET;
}

static void psmouse_receive_byte(struct ps2dev *ps2, u8 data)
{
    struct psmouse *psmouse = container_of(ps2, struct psmouse, ps2dev);
    if (!psmouse->protocol_handler) return;
    psmouse->packet[psmouse->pktcnt++] = data;
    psmouse_ret_t result = psmouse->protocol_handler(psmouse);
    if (result == PSMOUSE_BAD_DATA) psmouse->badbyte = data;
    if (result != PSMOUSE_GOOD_DATA || psmouse->pktcnt >= sizeof(psmouse->packet))
        psmouse->pktcnt = 0;
}

static int psmouse_set_rate(struct psmouse *psmouse, u8 rate)
{
    return ps2_command(&psmouse->ps2dev, &rate, PSMOUSE_CMD_SETRATE);
}

static bool psmouse_try_wheel(struct psmouse *psmouse, u8 second_rate, u8 id)
{
    u8 reply[2] = {};
    return !psmouse_set_rate(psmouse, 200) && !psmouse_set_rate(psmouse, second_rate) &&
           !psmouse_set_rate(psmouse, 80) &&
           !ps2_command(&psmouse->ps2dev, reply, PSMOUSE_CMD_GETID) && reply[0] == id;
}

static int psmouse_probe(struct psmouse *psmouse)
{
    struct input_dev *dev = psmouse->dev;
    struct ps2dev *ps2 = &psmouse->ps2dev;
    u8 resolution = 3;
    int err = ps2_command(ps2, NULL, PSMOUSE_CMD_RESET_DIS);
    if (err) return err;
    ps2_command(ps2, NULL, PSMOUSE_CMD_SETSCALE11);
    ps2_command(ps2, &resolution, PSMOUSE_CMD_SETRES);
    dev->name = "PS/2 Generic Mouse";
    dev->id = (struct input_id){BUS_I8042, 2, PSMOUSE_PS2, 0};
    input_set_capability(dev, EV_KEY, BTN_LEFT);
    input_set_capability(dev, EV_KEY, BTN_MIDDLE);
    input_set_capability(dev, EV_KEY, BTN_RIGHT);
    input_set_capability(dev, EV_REL, REL_X);
    input_set_capability(dev, EV_REL, REL_Y);
    psmouse->pktsize = 3;
    psmouse->protocol_handler = psmouse_process_byte;
    if (vmmouse && !vmmouse_detect(psmouse, true) && !vmmouse_init(psmouse)) {
        dev->id.product = PSMOUSE_VMMOUSE;
        dev->id.version = psmouse->model;
        dev->name = "VirtualPS/2 VMware VMMouse";
    } else if (psmouse_try_wheel(psmouse, 100, 3)) {
        psmouse->pktsize = 4;
        input_set_capability(dev, EV_REL, REL_WHEEL);
        dev->id.product = PSMOUSE_IMPS;
        dev->name = "ImPS/2 Generic Wheel Mouse";
        if (psmouse_try_wheel(psmouse, 200, 4)) {
            dev->id.product = PSMOUSE_IMEX;
            dev->name = "ImExPS/2 Generic Explorer Mouse";
            input_set_capability(dev, EV_KEY, BTN_SIDE);
            input_set_capability(dev, EV_KEY, BTN_EXTRA);
        }
    }
    psmouse_set_rate(psmouse, 200);
    return 0;
}

static void psmouse_stop(struct psmouse *psmouse)
{
    struct serio *port = psmouse->ps2dev.serio;
    ps2_command(&psmouse->ps2dev, NULL, PSMOUSE_CMD_DISABLE);
    serio_close(port);
    if (psmouse->disconnect) psmouse->disconnect(psmouse);
    serio_set_drvdata(port, NULL);
}

static int psmouse_connect(struct serio *port, struct serio_driver *drv)
{
    struct psmouse *psmouse = devm_kzalloc(&port->dev, sizeof(*psmouse), GFP_KERNEL);
    if (!psmouse) return -ENOMEM;
    struct input_dev *dev = devm_input_allocate_device(&port->dev);
    if (!dev) return -ENOMEM;
    psmouse->dev = dev;
    snprintf(psmouse->phys, sizeof(psmouse->phys), "%s/input0", port->phys);
    dev->phys = psmouse->phys;
    input_set_drvdata(dev, psmouse);
    ps2_init(&psmouse->ps2dev, port, NULL, psmouse_receive_byte);
    serio_set_drvdata(port, &psmouse->ps2dev);
    int err = serio_open(port, drv);
    if (err) {
        serio_set_drvdata(port, NULL);
        return err;
    }
    err = psmouse_probe(psmouse);
    if (!err) err = ps2_command(&psmouse->ps2dev, NULL, PSMOUSE_CMD_ENABLE);
    if (!err) err = input_register_device(dev);
    if (err) psmouse_stop(psmouse);
    return err;
}

static void psmouse_disconnect(struct serio *port)
{
    struct ps2dev *ps2 = serio_get_drvdata(port);
    struct psmouse *psmouse = container_of(ps2, struct psmouse, ps2dev);
    psmouse_stop(psmouse);
    input_unregister_device(psmouse->dev);
}

static const struct serio_device_id psmouse_ids[] = {
    { .type = SERIO_8042, .proto = SERIO_ANY, .id = SERIO_ANY, .extra = SERIO_ANY },
    { }
};
MODULE_DEVICE_TABLE(serio, psmouse_ids);
static struct serio_driver psmouse_drv = {
    .driver = { .name = "psmouse" }, .id_table = psmouse_ids,
    .connect = psmouse_connect, .disconnect = psmouse_disconnect, .interrupt = ps2_interrupt,
};

module_serio_driver(psmouse_drv);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("PS/2 mouse and VMware absolute pointer");

/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <linux/array_size.h>
#include <linux/io.h>

static unsigned char controller_inb(unsigned short port);
static void controller_outb(unsigned char value, unsigned short port);

#undef inb
#undef outb
#define inb controller_inb
#define outb controller_outb
#include "../../drivers/input/serio/i8042.c"
#undef outb
#undef inb

struct controller_byte {
    u8 status, data;
};

struct received_byte {
    struct serio *port;
    u8 data;
    unsigned int flags;
};

static struct serio keyboard, mouse;
static const struct controller_byte interleaved[] = {
    {I8042_STR_OBF, 0x38},
    {I8042_STR_OBF | I8042_STR_AUXDATA, 0x08},
    {I8042_STR_OBF | I8042_STR_AUXDATA, 0x00},
    {I8042_STR_OBF | I8042_STR_AUXDATA, 0x00},
    {I8042_STR_OBF, 0xb8},
    {I8042_STR_OBF | I8042_STR_PARITY, 0x1e},
    {I8042_STR_OBF | I8042_STR_AUXDATA | I8042_STR_TIMEOUT, 0x08},
};
static const struct received_byte expected[] = {
    {&keyboard, 0x38, 0},
    {&mouse, 0x08, 0},
    {&mouse, 0x00, 0},
    {&mouse, 0x00, 0},
    {&keyboard, 0xb8, 0},
    {&keyboard, 0x1e, SERIO_PARITY},
    {&mouse, 0x08, SERIO_TIMEOUT},
};
static size_t consumed, delivered, commands;
static u8 idle_status;

static unsigned char controller_inb(unsigned short port)
{
    if (port == I8042_STATUS_REG)
        return consumed < ARRAY_SIZE(interleaved) ? interleaved[consumed].status : idle_status;
    assert(port == I8042_DATA_REG && consumed < ARRAY_SIZE(interleaved));
    return interleaved[consumed++].data;
}

static void controller_outb(unsigned char value, unsigned short port)
{
    static const struct {
        unsigned short port;
        unsigned char data;
    } writes[] = {
        {I8042_COMMAND_REG, 0xd4}, {I8042_DATA_REG, 0xe8},
        {I8042_COMMAND_REG, 0xd4}, {I8042_DATA_REG, 3},
        {I8042_COMMAND_REG, 0xd4}, {I8042_DATA_REG, 0xf3},
        {I8042_COMMAND_REG, 0xd4}, {I8042_DATA_REG, 200},
        {I8042_COMMAND_REG, 0xd4}, {I8042_DATA_REG, 0xf4},
        {I8042_DATA_REG, 0xed},
    };
    assert(commands < ARRAY_SIZE(writes));
    assert(port == writes[commands].port && value == writes[commands].data);
    ++commands;
}

irqreturn_t serio_interrupt(struct serio *port, unsigned char data, unsigned int flags)
{
    assert(delivered < ARRAY_SIZE(expected));
    assert(port == expected[delivered].port && data == expected[delivered].data);
    assert(flags == expected[delivered].flags);
    ++delivered;
    return IRQ_HANDLED;
}

int main(void)
{
    kbd.serio = &keyboard;
    aux.serio = &mouse;
    keyboard.port_data = &kbd;
    mouse.port_data = &aux;

    /* IRQ12 can drain keyboard bytes. Status, rather than the IRQ number,
     * selects the owning serio port for each byte. */
    assert(i8042_interrupt(I8042_AUX_IRQ, &aux) == IRQ_HANDLED);
    assert(consumed == ARRAY_SIZE(interleaved) && delivered == ARRAY_SIZE(expected));

    /* A pending IRQ can outlive its byte. A floating bus is also empty. */
    assert(i8042_interrupt(I8042_KBD_IRQ, &kbd) == IRQ_NONE);
    idle_status = 0xff;
    assert(i8042_interrupt(I8042_AUX_IRQ, &aux) == IRQ_NONE);
    idle_status = 0;

    /* Each auxiliary command and parameter needs its own 0xd4 prefix. */
    assert(!i8042_write(&mouse, 0xe8));
    assert(!i8042_write(&mouse, 3));
    assert(!i8042_write(&mouse, 0xf3));
    assert(!i8042_write(&mouse, 200));
    assert(!i8042_write(&mouse, 0xf4));
    assert(!i8042_write(&keyboard, 0xed));
    assert(commands == 11);
    puts("i8042: interleaved IRQ routing, empty IRQs, error flags and AUX writes passed");
    return 0;
}

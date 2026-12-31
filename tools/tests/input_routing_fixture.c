/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "../../drivers/input/keyboard/atkbd-led.h"

static void test_keyboard_led_protocol(void)
{
    struct keyboard_led_command state = {.applied = 0xff};
    uint8_t byte;
    assert(!keyboard_led_next(&state, 0, 0, 1, &byte));
    assert(keyboard_led_next(&state, 0, 0, 0, &byte) && byte == 0xed);
    assert(!keyboard_led_reply(&state, 30));
    assert(!keyboard_led_next(&state, 4, 1, 0, &byte));
    assert(keyboard_led_reply(&state, 0xfa));
    assert(keyboard_led_next(&state, 4, 2, 0, &byte) && byte == 0);
    assert(keyboard_led_reply(&state, 0xfa));
    assert(state.applied == 0);
    assert(keyboard_led_next(&state, 4, 3, 0, &byte) && byte == 0xed);
    assert(keyboard_led_reply(&state, 0xfe));
    assert(keyboard_led_next(&state, 4, 4, 0, &byte) && byte == 0xed);
    assert(keyboard_led_reply(&state, 0xfa));
    assert(keyboard_led_next(&state, 4, 5, 0, &byte) && byte == 4);
    assert(keyboard_led_reply(&state, 0xfa));
    assert(!keyboard_led_next(&state, 4, 6, 0, &byte));
    assert(state.applied == 4);
    assert(keyboard_led_next(&state, 0, 7, 0, &byte));
    for (unsigned i = 1; i <= 3; ++i)
        assert(keyboard_led_next(&state, 0, 7 + i * 100000, 0, &byte));
    assert(!keyboard_led_next(&state, 0, 400007, 0, &byte));
    assert(!keyboard_led_next(&state, 0, 400008, 0, &byte));
    puts("PS/2 LEDs passed: ACK, RESEND, busy controller and bounded timeout recovery");
}

void input_routing_fixture_checks(void)
{
    test_keyboard_led_protocol();
}

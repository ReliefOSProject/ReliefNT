/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_I2C_TOUCHPAD_H
#define RELIEFNT_I2C_TOUCHPAD_H

#include <reliefnt/types.h>

/* Called by the BSP ACPI worker with firmware namespace access, IRQs enabled,
 * and no execution transaction. Input then runs in its own BSP thread. */
void i2c_touchpad_probe(void);
void i2c_touchpad_stop(void);

#endif

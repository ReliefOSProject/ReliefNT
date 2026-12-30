/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_I8042_INTERNAL_H
#define RELIEFNT_I8042_INTERNAL_H
/* Pump a reply through normal serio delivery during early, IRQ-off probe. */
void i8042_poll(struct serio *port);
#endif

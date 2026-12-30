/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _INPUT_CORE_H
#define _INPUT_CORE_H
#include <linux/input.h>

/* Caller serializes state changes with dev->event_lock. */
void input_handle_event(struct input_dev *dev, unsigned type, unsigned code, int value);
#endif

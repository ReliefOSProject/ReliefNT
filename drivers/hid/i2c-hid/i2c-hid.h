/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __I2C_HID_H
#define __I2C_HID_H
#include <linux/i2c.h>

struct i2chid_ops {
    int (*power_up)(struct i2chid_ops *);
    void (*power_down)(struct i2chid_ops *);
    void (*shutdown_tail)(struct i2chid_ops *);
};
int i2c_hid_core_probe(struct i2c_client *client, struct i2chid_ops *ops,
                       u16 hid_descriptor_address, u32 quirks);
void i2c_hid_core_remove(struct i2c_client *client);
void i2c_hid_core_shutdown(struct i2c_client *client);
#endif

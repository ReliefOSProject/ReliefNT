/* SPDX-License-Identifier: Apache-2.0 */
#ifndef I2C_CORE_H
#define I2C_CORE_H
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/preempt.h>
#include <linux/irqflags.h>

/* Only late power transitions require a non-sleeping transfer path. */
static inline bool i2c_in_atomic_xfer_mode(void)
{
    return system_state > SYSTEM_RUNNING && (irqs_disabled() || preempt_count());
}

static inline int __i2c_lock_bus_helper(struct i2c_adapter *adap)
{
    if (i2c_in_atomic_xfer_mode())
        return i2c_trylock_bus(adap, I2C_LOCK_SEGMENT) ? 0 : -EAGAIN;
    i2c_lock_bus(adap, I2C_LOCK_SEGMENT);
    return 0;
}

static inline int __i2c_check_suspended(struct i2c_adapter *adap)
{
    if (!test_bit(I2C_ALF_IS_SUSPENDED, &adap->locked_flags)) return 0;
    if (!test_and_set_bit(I2C_ALF_SUSPEND_REPORTED, &adap->locked_flags))
        dev_warn(&adap->dev, "Transfer while suspended\n");
    return -ESHUTDOWN;
}
#ifdef CONFIG_ACPI
#ifdef CONFIG_ACPI_I2C_OPREGION
int i2c_acpi_install_space_handler(struct i2c_adapter *adap);
void i2c_acpi_remove_space_handler(struct i2c_adapter *adap);
#endif
void i2c_acpi_register_devices(struct i2c_adapter *adap);
int i2c_acpi_get_irq(struct i2c_client *client, bool *wake_capable);
#endif
#endif

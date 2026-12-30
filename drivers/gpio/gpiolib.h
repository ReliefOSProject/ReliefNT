/* SPDX-License-Identifier: Apache-2.0 */
#ifndef GPIOLIB_H
#define GPIOLIB_H
#include <linux/gpio/driver.h>
#include <linux/gpio/consumer.h>
#include <linux/srcu.h>
#include <linux/gpio/machine.h>
#include <linux/cdev.h>
#include <linux/notifier.h>
#include <uapi/linux/gpio.h>

struct gpio_device {
    int id, base;
    struct device dev;
#ifdef CONFIG_GPIO_CDEV
    struct cdev chrdev;
    struct blocking_notifier_head line_state_notifier, device_notifier;
#endif
    struct gpio_chip __rcu *chip;
    struct gpio_desc *descs;
    u16 ngpio;
    bool can_sleep;
    char *label;
    void *data;
    struct list_head list, pin_ranges;
    struct srcu_struct srcu;
};

struct gpio_desc {
    struct gpio_device *gdev;
    unsigned long flags;
    struct mutex mutex;
    unsigned int users;
    unsigned int debounce_period_us;
    const char *name;
    const char *label;
};

enum {
    FLAG_REQUESTED, FLAG_IS_OUT, FLAG_ACTIVE_LOW, FLAG_OPEN_DRAIN,
    FLAG_USED_AS_IRQ, FLAG_IRQ_IS_ENABLED, FLAG_OPEN_SOURCE,
    FLAG_PULL_UP, FLAG_PULL_DOWN, FLAG_BIAS_DISABLE, FLAG_TRANSITORY,
    FLAG_EDGE_RISING, FLAG_EDGE_FALLING, FLAG_EVENT_CLOCK_REALTIME,
};
static inline int gpio_chip_hwgpio(const struct gpio_desc *desc)
{
    return desc - desc->gdev->descs;
}

#ifdef CONFIG_GPIO_CDEV
int gpiolib_cdev_register(struct gpio_device *gdev, dev_t devt);
void gpiolib_cdev_unregister(struct gpio_device *gdev);
static inline void gpiod_line_state_notify(struct gpio_desc *desc, unsigned long action)
{
    blocking_notifier_call_chain(&desc->gdev->line_state_notifier, action, desc);
}
#else
static inline int gpiolib_cdev_register(struct gpio_device *gdev, dev_t devt)
{
    (void)devt;
    return device_add(&gdev->dev);
}
static inline void gpiolib_cdev_unregister(struct gpio_device *gdev) { device_del(&gdev->dev); }
static inline void gpiod_line_state_notify(struct gpio_desc *desc, unsigned long action)
{
    (void)desc;
    (void)action;
}
#endif

void gpiod_clear_flags(struct gpio_desc *desc);
struct gpio_desc *gpiochip_get_desc(struct gpio_chip *gc, unsigned int offset);
int gpiod_set_transitory(struct gpio_desc *desc, bool transitory);
int gpiod_configure_flags(struct gpio_desc *desc, const char *id, unsigned long lookup,
                          enum gpiod_flags flags);
int gpiod_request_config(struct gpio_desc *desc, const char *label, unsigned long lookup,
                         enum gpiod_flags flags);
int gpio_prop_name(const struct fwnode_handle *node, const char *id, char *name, size_t size);
int gpio_count_references(const struct fwnode_handle *node, const char *id, unsigned int nargs);
struct gpio_desc *swnode_find_gpio(const struct fwnode_handle *node, const char *id,
                                    unsigned int index, unsigned long *flags);
#ifdef CONFIG_ACPI
void acpi_gpiochip_add(struct gpio_chip *gc);
void acpi_gpiochip_remove(struct gpio_chip *gc);
#else
static inline void acpi_gpiochip_add(struct gpio_chip *gc) { (void)gc; }
static inline void acpi_gpiochip_remove(struct gpio_chip *gc) { (void)gc; }
#endif
struct acpi_device;
int acpi_gpio_count(const struct fwnode_handle *node, const char *id);
struct gpio_desc *acpi_find_gpio(struct acpi_device *adev, const char *con_id, unsigned int index,
                                 enum gpiod_flags *flags, unsigned long *lookup);
#endif

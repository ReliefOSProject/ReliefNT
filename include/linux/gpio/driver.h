/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_GPIO_DRIVER_H
#define __LINUX_GPIO_DRIVER_H
#include <linux/device.h>
#include <linux/irq.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/irqdomain.h>

struct gpio_chip;
struct gpio_device;
struct gpio_desc;
enum gpio_lookup_flags;
enum gpiod_flags;
struct gpio_desc *gpiochip_request_own_desc(struct gpio_chip *gc, unsigned int hwnum,
                                            const char *label, enum gpio_lookup_flags lflags,
                                            enum gpiod_flags dflags);
void gpiochip_free_own_desc(struct gpio_desc *desc);
struct lock_class_key;

#define GPIO_LINE_DIRECTION_IN 1
#define GPIO_LINE_DIRECTION_OUT 0

struct gpio_irq_chip {
    struct irq_chip *chip;
    struct irq_domain *domain;
    const struct irq_domain_ops *domain_ops;
    irq_flow_handler_t handler;
    unsigned int default_type;
    int (*init_hw)(struct gpio_chip *gc);
    void (*init_valid_mask)(struct gpio_chip *gc, unsigned long *valid_mask,
                            unsigned int ngpios);
    unsigned long *valid_mask;
    bool initialized;
};

struct gpio_chip {
    const char *label;
    struct gpio_device *gpiodev;
    struct device *parent;
    struct fwnode_handle *fwnode;
    struct module *owner;
    int (*request)(struct gpio_chip *, unsigned int);
    void (*free)(struct gpio_chip *, unsigned int);
    int (*get_direction)(struct gpio_chip *, unsigned int);
    int (*direction_input)(struct gpio_chip *, unsigned int);
    int (*direction_output)(struct gpio_chip *, unsigned int, int);
    int (*get)(struct gpio_chip *, unsigned int);
    int (*get_multiple)(struct gpio_chip *, unsigned long *, unsigned long *);
    void (*set)(struct gpio_chip *, unsigned int, int);
    void (*set_multiple)(struct gpio_chip *, unsigned long *, unsigned long *);
    int (*set_config)(struct gpio_chip *, unsigned int, unsigned long);
    int (*to_irq)(struct gpio_chip *, unsigned int);
    int (*add_pin_ranges)(struct gpio_chip *);
    int (*init_valid_mask)(struct gpio_chip *, unsigned long *, unsigned int);
    int base;
    u16 ngpio;
    u16 offset;
    const char *const *names;
    bool can_sleep;
    struct gpio_irq_chip irq;
    unsigned long *valid_mask;
};

static inline void gpio_irq_chip_set_chip(struct gpio_irq_chip *girq, const struct irq_chip *chip)
{
    girq->chip = (struct irq_chip *)chip;
}

struct gpio_pin_range {
    struct list_head node;
    struct pinctrl_dev *pctldev;
    struct pinctrl_gpio_range range;
};
int gpiochip_generic_request(struct gpio_chip *gc, unsigned int offset);
void gpiochip_generic_free(struct gpio_chip *gc, unsigned int offset);
int gpiochip_generic_config(struct gpio_chip *gc, unsigned int offset, unsigned long config);
int gpiochip_add_pin_range(struct gpio_chip *gc, const char *name,
                           unsigned int gpio_offset, unsigned int pin_offset, unsigned int npins);
void gpiochip_remove_pin_ranges(struct gpio_chip *gc);
int gpiochip_add_data_with_key(struct gpio_chip *gc, void *data,
                               struct lock_class_key *lock_key, struct lock_class_key *request_key);
int devm_gpiochip_add_data_with_key(struct device *dev, struct gpio_chip *gc, void *data,
                                    struct lock_class_key *lock_key, struct lock_class_key *request_key);
#define gpiochip_add_data(gc, data) gpiochip_add_data_with_key(gc, data, NULL, NULL)
#define devm_gpiochip_add_data(dev, gc, data) \
    devm_gpiochip_add_data_with_key(dev, gc, data, NULL, NULL)
void gpiochip_remove(struct gpio_chip *gc);
void *gpiochip_get_data(struct gpio_chip *gc);
bool gpiochip_line_is_valid(const struct gpio_chip *gc, unsigned int offset);
struct gpio_device *gpiod_to_gpio_device(struct gpio_desc *desc);
struct gpio_chip *gpiod_to_chip(const struct gpio_desc *desc);
struct gpio_device *gpio_device_find_by_fwnode(const struct fwnode_handle *fwnode);
struct gpio_device *gpio_device_find_by_label(const char *label);
struct gpio_device *gpio_device_get(struct gpio_device *gdev);
void gpio_device_put(struct gpio_device *gdev);
int gpio_device_get_base(struct gpio_device *gdev);
const char *gpio_device_get_label(struct gpio_device *gdev);
struct gpio_chip *gpio_device_get_chip(struct gpio_device *gdev);
struct gpio_desc *gpio_device_get_desc(struct gpio_device *gdev, unsigned int hwnum);
struct device *gpio_device_to_device(struct gpio_device *gdev);
int gpiochip_lock_as_irq(struct gpio_chip *gc, unsigned int offset);
void gpiochip_unlock_as_irq(struct gpio_chip *gc, unsigned int offset);
void gpiochip_enable_irq(struct gpio_chip *gc, unsigned int offset);
void gpiochip_disable_irq(struct gpio_chip *gc, unsigned int offset);
int gpiochip_irq_reqres(struct irq_data *data);
void gpiochip_irq_relres(struct irq_data *data);
#define GPIOCHIP_IRQ_RESOURCE_HELPERS \
    .irq_request_resources = gpiochip_irq_reqres, \
    .irq_release_resources = gpiochip_irq_relres
#endif

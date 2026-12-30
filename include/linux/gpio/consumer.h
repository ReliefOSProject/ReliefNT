/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_GPIO_CONSUMER_H
#define __LINUX_GPIO_CONSUMER_H
#include <linux/bits.h>
#include <linux/types.h>

struct device;
struct gpio_desc;
struct gpio_device;
struct gpio_array;
struct gpio_descs {
    struct gpio_array *info;
    unsigned int ndescs;
    struct gpio_desc *desc[];
};
struct fwnode_handle;

#define GPIOD_FLAGS_BIT_DIR_SET BIT(0)
#define GPIOD_FLAGS_BIT_DIR_OUT BIT(1)
#define GPIOD_FLAGS_BIT_DIR_VAL BIT(2)
#define GPIOD_FLAGS_BIT_OPEN_DRAIN BIT(3)
#define GPIOD_FLAGS_BIT_NONEXCLUSIVE BIT(4)
enum gpiod_flags {
    GPIOD_ASIS = 0,
    GPIOD_IN = GPIOD_FLAGS_BIT_DIR_SET,
    GPIOD_OUT_LOW = GPIOD_IN | GPIOD_FLAGS_BIT_DIR_OUT,
    GPIOD_OUT_HIGH = GPIOD_OUT_LOW | GPIOD_FLAGS_BIT_DIR_VAL,
    GPIOD_OUT_LOW_OPEN_DRAIN = GPIOD_OUT_LOW | GPIOD_FLAGS_BIT_OPEN_DRAIN,
    GPIOD_OUT_HIGH_OPEN_DRAIN = GPIOD_OUT_HIGH | GPIOD_FLAGS_BIT_OPEN_DRAIN,
};

struct gpio_descs *gpiod_get_array(struct device *dev, const char *id, enum gpiod_flags flags);
struct gpio_descs *gpiod_get_array_optional(struct device *dev, const char *id, enum gpiod_flags flags);
void gpiod_put_array(struct gpio_descs *array);
struct gpio_descs *devm_gpiod_get_array(struct device *dev, const char *id, enum gpiod_flags flags);
struct gpio_descs *devm_gpiod_get_array_optional(struct device *dev, const char *id, enum gpiod_flags flags);
void devm_gpiod_put_array(struct device *dev, struct gpio_descs *array);
int gpiod_get_array_value(unsigned int count, struct gpio_desc **descs,
    struct gpio_array *info, unsigned long *values);
int gpiod_get_array_value_cansleep(unsigned int count, struct gpio_desc **descs,
    struct gpio_array *info, unsigned long *values);
int gpiod_set_array_value(unsigned int count, struct gpio_desc **descs,
    struct gpio_array *info, unsigned long *values);
int gpiod_set_array_value_cansleep(unsigned int count, struct gpio_desc **descs,
    struct gpio_array *info, unsigned long *values);
int gpiod_get_raw_array_value(unsigned int count, struct gpio_desc **descs,
    struct gpio_array *info, unsigned long *values);
int gpiod_get_raw_array_value_cansleep(unsigned int count, struct gpio_desc **descs,
    struct gpio_array *info, unsigned long *values);
int gpiod_set_raw_array_value(unsigned int count, struct gpio_desc **descs,
    struct gpio_array *info, unsigned long *values);
int gpiod_set_raw_array_value_cansleep(unsigned int count, struct gpio_desc **descs,
    struct gpio_array *info, unsigned long *values);
int gpiod_count(struct device *dev, const char *id);
int gpiod_set_consumer_name(struct gpio_desc *desc, const char *name);
void gpiod_toggle_active_low(struct gpio_desc *desc);
struct gpio_desc *fwnode_gpiod_get_index(struct fwnode_handle *node, const char *id, int index,
                                         enum gpiod_flags flags, const char *label);
struct gpio_desc *devm_fwnode_gpiod_get_index(struct device *dev, struct fwnode_handle *node,
                                              const char *id, int index, enum gpiod_flags flags,
                                              const char *label);
struct gpio_desc *gpiod_get(struct device *dev, const char *con_id, enum gpiod_flags flags);
struct gpio_desc *gpiod_get_optional(struct device *dev, const char *con_id, enum gpiod_flags flags);
struct gpio_desc *gpiod_get_index(struct device *dev, const char *con_id, unsigned int idx,
                                  enum gpiod_flags flags);
struct gpio_desc *gpiod_get_index_optional(struct device *dev, const char *con_id, unsigned int idx,
                                           enum gpiod_flags flags);
void gpiod_put(struct gpio_desc *desc);
struct gpio_desc *devm_gpiod_get(struct device *dev, const char *con_id, enum gpiod_flags flags);
struct gpio_desc *devm_gpiod_get_optional(struct device *dev, const char *con_id, enum gpiod_flags flags);
struct gpio_desc *devm_gpiod_get_index(struct device *dev, const char *con_id, unsigned int idx,
                                       enum gpiod_flags flags);
struct gpio_desc *devm_gpiod_get_index_optional(struct device *dev, const char *con_id, unsigned int idx,
                                                enum gpiod_flags flags);
void devm_gpiod_put(struct device *dev, struct gpio_desc *desc);
int gpiod_set_config(struct gpio_desc *desc, unsigned long config);
int gpiod_set_debounce(struct gpio_desc *desc, unsigned int debounce);
int gpiod_direction_input(struct gpio_desc *desc);
int gpiod_direction_output(struct gpio_desc *desc, int value);
int gpiod_direction_output_raw(struct gpio_desc *desc, int value);
int gpiod_get_direction(struct gpio_desc *desc);
int gpiod_get_value(const struct gpio_desc *desc);
int gpiod_get_value_cansleep(const struct gpio_desc *desc);
int gpiod_get_raw_value(const struct gpio_desc *desc);
int gpiod_get_raw_value_cansleep(const struct gpio_desc *desc);
void gpiod_set_value(struct gpio_desc *desc, int value);
void gpiod_set_value_cansleep(struct gpio_desc *desc, int value);
void gpiod_set_raw_value(struct gpio_desc *desc, int value);
void gpiod_set_raw_value_cansleep(struct gpio_desc *desc, int value);
int gpiod_is_active_low(const struct gpio_desc *desc);
int gpiod_cansleep(const struct gpio_desc *desc);
int gpiod_to_irq(const struct gpio_desc *desc);
#endif

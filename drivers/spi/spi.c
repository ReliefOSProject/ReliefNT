/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/device/class.h>
#include <linux/export.h>
#include <linux/gpio/consumer.h>
#include <linux/idr.h>
#include <linux/init.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/printk.h>
#include <linux/property.h>
#include <linux/sysfs.h>
#include "internals.h"

static DEFINE_IDA(spi_bus_ida);
static DEFINE_MUTEX(board_lock);
static LIST_HEAD(board_list);
static LIST_HEAD(spi_controller_list);

struct boardinfo {
    struct list_head list;
    struct spi_board_info info;
};

static const struct spi_device_id *spi_match_id(const struct spi_device_id *id, const char *name)
{
    if (id)
        for (; *id->name; ++id)
            if (!strcmp(id->name, name)) return id;
    return NULL;
}

const struct spi_device_id *spi_get_device_id(const struct spi_device *spi)
{
    const struct device_driver *driver = spi->dev.driver;
    return driver ? spi_match_id(to_spi_driver(driver)->id_table, spi->modalias) : NULL;
}
EXPORT_SYMBOL_GPL(spi_get_device_id);

const void *spi_get_device_match_data(const struct spi_device *spi)
{
    const void *match = device_get_match_data(&spi->dev);
    if (match) return match;
    const struct spi_device_id *id = spi_get_device_id(spi);
    return id ? (const void *)id->driver_data : NULL;
}
EXPORT_SYMBOL_GPL(spi_get_device_match_data);

static int spi_match_device(struct device *dev, const struct device_driver *driver)
{
    struct spi_device *spi = to_spi_device(dev);
    if (spi->driver_override) return !strcmp(spi->driver_override, driver->name);
#ifdef CONFIG_ACPI
    if (acpi_match_device(driver->acpi_match_table, dev)) return 1;
#endif
    const struct spi_device_id *ids = to_spi_driver(driver)->id_table;
    return ids ? spi_match_id(ids, spi->modalias) != NULL : !strcmp(driver->name, spi->modalias);
}

static int spi_probe(struct device *dev)
{
    struct spi_driver *drv = to_spi_driver(dev->driver);
    int err = dev_pm_domain_attach(dev, true);
    if (err) return err;
    if (drv->probe) err = drv->probe(to_spi_device(dev));
    if (err) dev_pm_domain_detach(dev, true);
    return err;
}

static void spi_remove(struct device *dev)
{
    struct spi_driver *drv = to_spi_driver(dev->driver);
    if (drv->remove) drv->remove(to_spi_device(dev));
    dev_pm_domain_detach(dev, true);
}

static void spi_shutdown(struct device *dev)
{
    struct spi_driver *drv = dev->driver ? to_spi_driver(dev->driver) : NULL;
    if (drv && drv->shutdown) drv->shutdown(to_spi_device(dev));
}

static int spi_uevent(const struct device *dev, struct kobj_uevent_env *env)
{
    int ret = acpi_device_uevent_modalias(dev, env);
    if (ret != -ENODEV) return ret;
    return add_uevent_var(env, "MODALIAS=" SPI_MODULE_PREFIX "%s", to_spi_device(dev)->modalias);
}

static ssize_t modalias_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    int ret = acpi_device_modalias(dev, buf, PAGE_SIZE - 1);
    if (ret != -ENODEV) return ret;
    return sysfs_emit(buf, SPI_MODULE_PREFIX "%s\n", to_spi_device(dev)->modalias);
}
static DEVICE_ATTR_RO(modalias);

static ssize_t driver_override_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    device_lock(dev);
    ssize_t n = sysfs_emit(buf, "%s\n", to_spi_device(dev)->driver_override);
    device_unlock(dev);
    return n;
}

static ssize_t driver_override_store(struct device *dev, struct device_attribute *attr,
                                     const char *buf, size_t count)
{
    (void)attr;
    int err = driver_set_override(dev, &to_spi_device(dev)->driver_override, buf, count);
    return err ? err : (ssize_t)count;
}
static DEVICE_ATTR_RW(driver_override);

static struct attribute *spi_dev_attrs[] = {
    &dev_attr_modalias.attr, &dev_attr_driver_override.attr, NULL,
};
static const struct attribute_group spi_dev_group = { .attrs = spi_dev_attrs };
static const struct attribute_group *spi_dev_groups[] = {
    &spi_dev_group, &spi_device_statistics_group, NULL,
};
const struct bus_type spi_bus_type = {
    .name = "spi", .dev_groups = spi_dev_groups, .match = spi_match_device,
    .uevent = spi_uevent, .probe = spi_probe, .remove = spi_remove, .shutdown = spi_shutdown,
};
EXPORT_SYMBOL_GPL(spi_bus_type);

int __spi_register_driver(struct module *owner, struct spi_driver *drv)
{
    drv->driver.bus = &spi_bus_type;
    drv->driver.owner = owner;
    return driver_register(&drv->driver);
}
EXPORT_SYMBOL_GPL(__spi_register_driver);

static void spidev_release(struct device *dev)
{
    struct spi_device *spi = to_spi_device(dev);
    spi_controller_put(spi->controller);
    free_percpu(spi->pcpu_statistics);
    kfree(spi->driver_override);
    kfree(spi);
}

struct spi_device *spi_alloc_device(struct spi_controller *ctlr)
{
    if (!spi_controller_get(ctlr)) return NULL;
    struct spi_device *spi = kzalloc(sizeof(*spi), GFP_KERNEL);
    if (!spi) {
        spi_controller_put(ctlr);
        return NULL;
    }
    spi->dev.parent = &ctlr->dev;
    spi->dev.bus = &spi_bus_type;
    spi->dev.release = spidev_release;
    spi->controller = ctlr;
    spi->mode = ctlr->buswidth_override_bits;
    spi->cs_index_mask = BIT(0);
    memset(&spi->chip_select[1], 0xff, SPI_CS_CNT_MAX - 1);
    device_initialize(&spi->dev);
    spi->pcpu_statistics = alloc_percpu(struct spi_statistics);
    if (!spi->pcpu_statistics) {
        spi_dev_put(spi);
        return NULL;
    }
    return spi;
}
EXPORT_SYMBOL_GPL(spi_alloc_device);

static int spi_check_cs(struct device *dev, void *data)
{
    struct spi_device *spi = data;
    struct spi_device *other = to_spi_device(dev);
    if (other->controller != spi->controller) return 0;
    for (unsigned int i = 0; i < SPI_CS_CNT_MAX; ++i) {
        u8 cs = spi_get_chipselect(spi, i);
        if (cs == 0xff) continue;
        for (unsigned int j = 0; j < SPI_CS_CNT_MAX; ++j)
            if (cs == spi_get_chipselect(other, j)) return -EBUSY;
    }
    return 0;
}

static int spi_dev_set_name(struct spi_device *spi)
{
    struct device *dev = &spi->dev;
#ifdef CONFIG_ACPI
    if (ACPI_COMPANION(dev)) return dev_set_name(dev, "spi-%s", acpi_dev_name(ACPI_COMPANION(dev)));
#endif
    const struct software_node *node = to_software_node(dev_fwnode(dev));
    if (node && node->name) return dev_set_name(dev, "spi-%s", node->name);
    return dev_set_name(dev, "%s.%u", dev_name(&spi->controller->dev), spi_get_chipselect(spi, 0));
}

static int __spi_add_device(struct spi_device *spi)
{
    struct spi_controller *ctlr = spi->controller;
    if (!device_is_registered(&ctlr->dev)) return -ENODEV;
    if (!spi->cs_index_mask) spi->cs_index_mask = BIT(0);
    if ((spi->cs_index_mask & (spi->cs_index_mask - 1)) &&
        !(ctlr->flags & SPI_CONTROLLER_MULTI_CS)) return -EINVAL;
    for (unsigned int i = 0; i < SPI_CS_CNT_MAX; ++i) {
        u8 cs = spi_get_chipselect(spi, i);
        if (cs == 0xff && !(spi->cs_index_mask & BIT(i))) continue;
        if (cs >= ctlr->num_chipselect) return -EINVAL;
        for (unsigned int j = 0; j < i; ++j)
            if (cs == spi_get_chipselect(spi, j)) return -EBUSY;
        if (ctlr->cs_gpiods) spi_set_csgpiod(spi, i, ctlr->cs_gpiods[cs]);
    }
    int ret = spi_dev_set_name(spi);
    if (!ret) ret = bus_for_each_dev(&spi_bus_type, NULL, spi, spi_check_cs);
    if (!ret) ret = spi_setup(spi);
    if (ret) return ret;
    ret = device_add(&spi->dev);
    if (ret && ctlr->cleanup) ctlr->cleanup(spi);
    return ret;
}

int spi_add_device(struct spi_device *spi)
{
    struct spi_controller *ctlr = spi->controller;
    mutex_lock(&ctlr->add_lock);
    int ret = __spi_add_device(spi);
    mutex_unlock(&ctlr->add_lock);
    return ret;
}
EXPORT_SYMBOL_GPL(spi_add_device);

struct spi_device *spi_new_device(struct spi_controller *ctlr, struct spi_board_info *info)
{
    if (!info || info->chip_select >= 0xff) return NULL;
    struct spi_device *spi = spi_alloc_device(ctlr);
    if (!spi) return NULL;
    spi_set_chipselect(spi, 0, info->chip_select);
    spi->max_speed_hz = info->max_speed_hz;
    spi->mode |= info->mode;
    spi->irq = info->irq;
    spi->dev.platform_data = (void *)info->platform_data;
    spi->controller_data = info->controller_data;
    strscpy(spi->modalias, info->modalias, sizeof(spi->modalias));
    if (info->swnode && device_add_software_node(&spi->dev, info->swnode)) goto err;
    if (!spi_add_device(spi)) return spi;
    if (info->swnode) device_remove_software_node(&spi->dev);
err:
    spi_dev_put(spi);
    return NULL;
}
EXPORT_SYMBOL_GPL(spi_new_device);

struct spi_device *spi_new_ancillary_device(struct spi_device *parent, u8 cs)
{
    struct spi_device *spi = spi_alloc_device(parent->controller);
    if (!spi) return ERR_PTR(-ENOMEM);
    spi->max_speed_hz = parent->max_speed_hz;
    spi->mode = parent->mode;
    spi_set_chipselect(spi, 0, cs);
    strscpy(spi->modalias, "dummy", sizeof(spi->modalias));
    /* Called from the primary device's probe with add_lock held. */
    int err = __spi_add_device(spi);
    if (!err) return spi;
    spi_dev_put(spi);
    return ERR_PTR(err);
}
EXPORT_SYMBOL_GPL(spi_new_ancillary_device);

void spi_unregister_device(struct spi_device *spi)
{
    if (!spi) return;
#ifdef CONFIG_ACPI
    if (ACPI_COMPANION(&spi->dev)) acpi_device_clear_enumerated(ACPI_COMPANION(&spi->dev));
#endif
    device_del(&spi->dev);
    if (spi->controller->cleanup) spi->controller->cleanup(spi);
    device_remove_software_node(&spi->dev);
    spi_dev_put(spi);
}
EXPORT_SYMBOL_GPL(spi_unregister_device);

int spi_register_board_info(const struct spi_board_info *info, unsigned int n)
{
    if (!n) return 0;
    struct boardinfo *batch = kcalloc(n, sizeof(*batch), GFP_KERNEL);
    if (!batch) return -ENOMEM;
    mutex_lock(&board_lock);
    for (unsigned int i = 0; i < n; ++i) {
        batch[i].info = info[i];
        list_add_tail(&batch[i].list, &board_list);
        struct spi_controller *ctlr;
        list_for_each_entry(ctlr, &spi_controller_list, list)
            if (ctlr->bus_num == info[i].bus_num) spi_new_device(ctlr, &batch[i].info);
    }
    mutex_unlock(&board_lock);
    return 0;
}
EXPORT_SYMBOL_GPL(spi_register_board_info);

static void spi_controller_release(struct device *dev)
{
    struct spi_controller *ctlr = container_of(dev, struct spi_controller, dev);
    free_percpu(ctlr->pcpu_statistics);
    kfree(ctlr);
}

static const struct attribute_group *spi_controller_groups[] = {
    &spi_controller_statistics_group, NULL,
};

const struct class spi_master_class = {
    .name = "spi_master", .dev_release = spi_controller_release, .dev_groups = spi_controller_groups,
};
#ifdef CONFIG_SPI_SLAVE
static const struct class spi_slave_class = {
    .name = "spi_slave", .dev_release = spi_controller_release, .dev_groups = spi_controller_groups,
};
#endif

/** @brief Allocate the controller and its aligned driver data with one device lifetime. */
struct spi_controller *__spi_alloc_controller(struct device *dev, unsigned int size, bool target)
{
#ifndef CONFIG_SPI_SLAVE
    if (target) return NULL;
#endif
    if (!dev) return NULL;
    size_t data_offset = (sizeof(struct spi_controller) + 63U) & ~(size_t)63U;
    struct spi_controller *ctlr = kzalloc(data_offset + size, GFP_KERNEL);
    if (!ctlr) return NULL;
    device_initialize(&ctlr->dev);
    ctlr->dev.parent = dev;
    ctlr->dev.class = &spi_master_class;
#ifdef CONFIG_SPI_SLAVE
    if (target) ctlr->dev.class = &spi_slave_class;
#endif
    ctlr->target = target;
    ctlr->bus_num = -1;
    ctlr->num_chipselect = 1;
    INIT_LIST_HEAD(&ctlr->list);
    INIT_LIST_HEAD(&ctlr->queue);
    spin_lock_init(&ctlr->bus_lock_spinlock);
    spin_lock_init(&ctlr->queue_lock);
    mutex_init(&ctlr->bus_lock_mutex);
    mutex_init(&ctlr->io_mutex);
    mutex_init(&ctlr->add_lock);
    pm_suspend_ignore_children(&ctlr->dev, true);
    spi_controller_set_devdata(ctlr, (char *)ctlr + data_offset);
    return ctlr;
}
EXPORT_SYMBOL_GPL(__spi_alloc_controller);

static void devm_spi_release(void *data) { spi_controller_put(data); }

struct spi_controller *__devm_spi_alloc_controller(struct device *dev, unsigned int size, bool target)
{
    struct spi_controller *ctlr = __spi_alloc_controller(dev, size, target);
    if (!ctlr) return NULL;
    if (devm_add_action_or_reset(dev, devm_spi_release, ctlr)) return NULL;
    ctlr->devm_allocated = true;
    return ctlr;
}
EXPORT_SYMBOL_GPL(__devm_spi_alloc_controller);

static int spi_get_gpio_descs(struct spi_controller *ctlr)
{
    struct device *parent = ctlr->dev.parent;
    int count = gpiod_count(parent, "cs");
    if (count == -ENOENT || count == -ENOSYS) return 0;
    if (count < 0) return count;
    if (count > 255) return -EINVAL;
    if (count > ctlr->num_chipselect) ctlr->num_chipselect = count;
    if (!count) return 0;
    ctlr->cs_gpiods = devm_kcalloc(parent, ctlr->num_chipselect, sizeof(*ctlr->cs_gpiods), GFP_KERNEL);
    if (!ctlr->cs_gpiods) return -ENOMEM;
    ctlr->unused_native_cs = -1;
    for (int i = 0; i < count; ++i) {
        struct gpio_desc *gpio = devm_gpiod_get_index_optional(parent, "cs", i, GPIOD_OUT_LOW);
        if (IS_ERR(gpio)) return PTR_ERR(gpio);
        if (!gpio && ctlr->max_native_cs > 0 && i >= ctlr->max_native_cs) return -EINVAL;
        if (gpio && ctlr->unused_native_cs < 0) ctlr->unused_native_cs = i;
        ctlr->cs_gpiods[i] = gpio;
    }
    ctlr->mode_bits |= SPI_CS_HIGH;
    return 0;
}

/** @brief Publish a bus, start its queue, then enumerate wired peripherals. */
int spi_register_controller(struct spi_controller *ctlr)
{
    if (!ctlr || !ctlr->dev.parent) return -EINVAL;
    if (!ctlr->transfer && !ctlr->transfer_one && !ctlr->transfer_one_message) return -EINVAL;
    if (ctlr->transfer_one && ctlr->transfer_one_message) return -EINVAL;
    if (device_is_registered(&ctlr->dev)) return -EBUSY;
    int id = ctlr->bus_num;
    id = id < 0 ? ida_alloc_max(&spi_bus_ida, 32767, GFP_KERNEL) :
                  ida_alloc_range(&spi_bus_ida, id, id, GFP_KERNEL);
    if (id < 0) return id == -ENOSPC && ctlr->bus_num >= 0 ? -EBUSY : id;
    ctlr->bus_num = id;
    init_completion(&ctlr->xfer_completion);
    init_completion(&ctlr->cur_msg_completion);
    memset(ctlr->last_cs, 0xff, sizeof(ctlr->last_cs));
    if (!ctlr->max_dma_len) ctlr->max_dma_len = __INT_MAX__;
    int ret = dev_set_name(&ctlr->dev, "spi%u", id);
    if (!ret && !ctlr->target && ctlr->use_gpio_descriptors) ret = spi_get_gpio_descs(ctlr);
    if (!ret && (!ctlr->num_chipselect || ctlr->num_chipselect > 255)) ret = -EINVAL;
    if (ret) goto release_id;
    ctlr->pcpu_statistics = alloc_percpu(struct spi_statistics);
    if (!ctlr->pcpu_statistics) { ret = -ENOMEM; goto release_id; }
    ret = device_add(&ctlr->dev);
    if (ret) goto release_stats;
    ret = spi_controller_initialize_queue(ctlr);
    if (ret) {
        device_del(&ctlr->dev);
        goto release_stats;
    }
    mutex_lock(&board_lock);
    list_add_tail(&ctlr->list, &spi_controller_list);
    struct boardinfo *board;
    list_for_each_entry(board, &board_list, list)
        if (board->info.bus_num == id) spi_new_device(ctlr, &board->info);
    mutex_unlock(&board_lock);
    acpi_register_spi_devices(ctlr);
    return 0;
release_stats:
    free_percpu(ctlr->pcpu_statistics);
    ctlr->pcpu_statistics = NULL;
release_id:
    ida_free(&spi_bus_ida, id);
    return ret;
}
EXPORT_SYMBOL_GPL(spi_register_controller);

static int unregister_child(struct device *dev, void *data)
{
    (void)data;
    if (dev->bus == &spi_bus_type) spi_unregister_device(to_spi_device(dev));
    return 0;
}

void spi_unregister_controller(struct spi_controller *ctlr)
{
    mutex_lock(&board_lock);
    list_del_init(&ctlr->list);
    mutex_unlock(&board_lock);
    mutex_lock(&ctlr->add_lock);
    device_for_each_child_reverse(&ctlr->dev, NULL, unregister_child);
    spi_destroy_queue(ctlr);
    device_del(&ctlr->dev);
    mutex_unlock(&ctlr->add_lock);
    ida_free(&spi_bus_ida, ctlr->bus_num);
    if (!ctlr->devm_allocated) spi_controller_put(ctlr);
}
EXPORT_SYMBOL_GPL(spi_unregister_controller);

static void devm_spi_unregister(void *data) { spi_unregister_controller(data); }

int devm_spi_register_controller(struct device *dev, struct spi_controller *ctlr)
{
    int ret = spi_register_controller(ctlr);
    if (!ret) ret = devm_add_action_or_reset(dev, devm_spi_unregister, ctlr);
    return ret;
}
EXPORT_SYMBOL_GPL(devm_spi_register_controller);

static int __init spi_init(void)
{
    int rc = bus_register(&spi_bus_type);
    if (rc) return rc;
    rc = class_register(&spi_master_class);
#ifdef CONFIG_SPI_SLAVE
    if (!rc) {
        rc = class_register(&spi_slave_class);
        if (rc) class_unregister(&spi_master_class);
    }
#endif
    if (rc) bus_unregister(&spi_bus_type);
    return rc;
}
postcore_initcall(spi_init);

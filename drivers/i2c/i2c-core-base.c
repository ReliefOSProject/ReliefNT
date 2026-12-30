/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/i2c.h>
#include <linux/errno.h>
#include <linux/idr.h>
#include <linux/irqdomain.h>
#include <linux/irq.h>
#include <linux/jiffies.h>
#include <linux/init.h>
#include <linux/ioport.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include "i2c-core.h"

static DEFINE_IDR(adapters);
static DEFINE_SPINLOCK(adapter_lock);

static void adapter_release(struct device *dev)
{
    complete(&to_i2c_adapter(dev)->dev_released);
}

static void client_release(struct device *dev)
{
    struct i2c_client *client = to_i2c_client(dev);
    put_device(&client->adapter->dev);
    kfree(client);
}

struct i2c_adapter *i2c_verify_adapter(struct device *dev)
{
    return dev && dev->type == &i2c_adapter_type ? to_i2c_adapter(dev) : NULL;
}
EXPORT_SYMBOL(i2c_verify_adapter);

struct i2c_client *i2c_verify_client(struct device *dev)
{
    return dev && dev->type == &i2c_client_type ? to_i2c_client(dev) : NULL;
}
EXPORT_SYMBOL(i2c_verify_client);

static ssize_t name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct i2c_adapter *adap = i2c_verify_adapter(dev);
    return sysfs_emit(buf, "%s\n", adap ? adap->name : to_i2c_client(dev)->name);
}
static DEVICE_ATTR_RO(name);

static ssize_t modalias_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    int len = acpi_device_modalias(dev, buf, PAGE_SIZE - 1);
    return len == -ENODEV ? sysfs_emit(buf, I2C_MODULE_PREFIX "%s\n", to_i2c_client(dev)->name) : len;
}
static DEVICE_ATTR_RO(modalias);

static struct attribute *i2c_adapter_attrs[] = { &dev_attr_name.attr, NULL };
static struct attribute *i2c_client_attrs[] = { &dev_attr_name.attr, &dev_attr_modalias.attr, NULL };
ATTRIBUTE_GROUPS(i2c_adapter);
ATTRIBUTE_GROUPS(i2c_client);
const struct device_type i2c_adapter_type = {
    .name = "i2c_adapter", .release = adapter_release, .groups = i2c_adapter_groups,
};
const struct device_type i2c_client_type = {
    .name = "i2c_client", .release = client_release, .groups = i2c_client_groups,
};
EXPORT_SYMBOL(i2c_adapter_type);
EXPORT_SYMBOL(i2c_client_type);

const struct i2c_device_id *i2c_match_id(const struct i2c_device_id *ids,
                                         const struct i2c_client *client)
{
    if (ids)
        for (; ids->name[0]; ++ids)
            if (!__builtin_strcmp(ids->name, client->name))
                return ids;
    return NULL;
}
EXPORT_SYMBOL(i2c_match_id);

const struct i2c_device_id *i2c_client_get_device_id(const struct i2c_client *client)
{
    return client->dev.driver ?
        i2c_match_id(to_i2c_driver(client->dev.driver)->id_table, client) : NULL;
}
EXPORT_SYMBOL(i2c_client_get_device_id);

const void *i2c_get_match_data(const struct i2c_client *client)
{
    const void *data = device_get_match_data(&client->dev);
    if (data) return data;
    const struct i2c_device_id *id = i2c_client_get_device_id(client);
    return id ? (const void *)id->driver_data : NULL;
}
EXPORT_SYMBOL(i2c_get_match_data);

static int i2c_device_match(struct device *dev, const struct device_driver *drv)
{
    struct i2c_client *client = i2c_verify_client(dev);
    if (!client) return 0;
#ifdef CONFIG_ACPI
    if (acpi_match_device(drv->acpi_match_table, dev)) return 1;
#endif
    return i2c_match_id(to_i2c_driver(drv)->id_table, client) != NULL;
}

static int i2c_device_uevent(const struct device *dev, struct kobj_uevent_env *env)
{
    if (dev->type != &i2c_client_type) return 0;
    int ret = acpi_device_uevent_modalias(dev, env);
    if (ret != -ENODEV) return ret;
    return add_uevent_var(env, "MODALIAS=" I2C_MODULE_PREFIX "%s",
                          to_i2c_client((struct device *)dev)->name);
}

static int i2c_host_notify_irq_map(struct irq_domain *domain, unsigned int irq, irq_hw_number_t addr)
{
    (void)domain;
    (void)addr;
    irq_set_chip_and_handler(irq, &dummy_irq_chip, handle_simple_irq);
    return 0;
}

static const struct irq_domain_ops i2c_host_notify_irq_ops = { .map = i2c_host_notify_irq_map };

static int i2c_setup_host_notify_irq_domain(struct i2c_adapter *adap)
{
    if (!i2c_check_functionality(adap, I2C_FUNC_SMBUS_HOST_NOTIFY)) return 0;
    struct device *parent = adap->dev.parent;
    struct irq_domain *domain = irq_domain_create_linear(parent ? dev_fwnode(parent) : NULL,
                                                          128, &i2c_host_notify_irq_ops, adap);
    if (!domain) return -ENOMEM;
    irq_domain_set_pm_device(domain, parent);
    adap->host_notify_domain = domain;
    return 0;
}

static void i2c_host_notify_irq_teardown(struct i2c_adapter *adap)
{
    struct irq_domain *domain = adap->host_notify_domain;
    if (!domain) return;
    for (unsigned int addr = 0; addr < 128; ++addr) {
        unsigned int irq = irq_find_mapping(domain, addr);
        if (irq) irq_dispose_mapping(irq);
    }
    irq_domain_remove(domain);
    adap->host_notify_domain = NULL;
}

int i2c_handle_smbus_host_notify(struct i2c_adapter *adap, unsigned short addr)
{
    if (!adap) return -EINVAL;
    if (!adap->host_notify_domain) return -ENXIO;
    unsigned int irq = irq_find_mapping(adap->host_notify_domain, addr);
    return irq ? generic_handle_irq_safe(irq) : -ENXIO;
}
EXPORT_SYMBOL_GPL(i2c_handle_smbus_host_notify);

static int i2c_device_probe(struct device *dev)
{
    struct i2c_client *client = to_i2c_client(dev);
    struct i2c_driver *drv = to_i2c_driver(dev->driver);
    client->irq = client->init_irq;
    bool notify = !client->irq && (client->flags & I2C_CLIENT_HOST_NOTIFY);
    if (notify) {
        pm_runtime_get_sync(&client->adapter->dev);
        if (!(client->flags & I2C_CLIENT_TEN) && client->adapter->host_notify_domain)
            client->irq = irq_create_mapping(client->adapter->host_notify_domain, client->addr);
    }
#ifdef CONFIG_ACPI
    if (!client->irq && !notify && ACPI_COMPANION(dev)) {
        bool wake = false;
        int irq = i2c_acpi_get_irq(client, &wake);
        if (irq == -EPROBE_DEFER) return irq;
        if (irq > 0) client->irq = irq;
        if (wake) client->flags |= I2C_CLIENT_WAKE;
    }
#endif
    if (client->flags & I2C_CLIENT_WAKE) device_init_wakeup(dev, true);
    bool power_on = !i2c_acpi_waive_d0_probe(dev);
    int ret = dev_pm_domain_attach(dev, power_on);
    if (!ret) {
        ret = drv->probe ? drv->probe(client) : -ENODEV;
        if (ret) dev_pm_domain_detach(dev, power_on);
    }
    if (ret) {
        if (notify) pm_runtime_put_sync(&client->adapter->dev);
        device_init_wakeup(dev, false);
    }
    return ret;
}

static void remove_client(struct device *dev)
{
    struct i2c_driver *drv = to_i2c_driver(dev->driver);
    if (drv->remove)
        drv->remove(to_i2c_client(dev));
    dev_pm_domain_detach(dev, true);
    struct i2c_client *client = to_i2c_client(dev);
    device_init_wakeup(dev, false);
    if (!client->init_irq && (client->flags & I2C_CLIENT_HOST_NOTIFY))
        pm_runtime_put(&client->adapter->dev);
    client->irq = client->init_irq;
}

static void shutdown_client(struct device *dev)
{
    if (dev->driver && to_i2c_driver(dev->driver)->shutdown)
        to_i2c_driver(dev->driver)->shutdown(to_i2c_client(dev));
}

const struct bus_type i2c_bus_type = {
    .name = "i2c", .match = i2c_device_match, .probe = i2c_device_probe,
    .uevent = i2c_device_uevent,
    .remove = remove_client, .shutdown = shutdown_client,
};
EXPORT_SYMBOL(i2c_bus_type);

static int __init i2c_init(void)
{
    return bus_register(&i2c_bus_type);
}
postcore_initcall(i2c_init);

int i2c_register_driver(struct module *owner, struct i2c_driver *drv)
{
    drv->driver.owner = owner;
    drv->driver.bus = &i2c_bus_type;
    return driver_register(&drv->driver);
}
EXPORT_SYMBOL(i2c_register_driver);

void i2c_del_driver(struct i2c_driver *drv)
{
    driver_unregister(&drv->driver);
}
EXPORT_SYMBOL(i2c_del_driver);

static void i2c_adapter_lock_bus(struct i2c_adapter *adap, unsigned int flags)
{
    (void)flags;
    rt_mutex_lock(&adap->bus_lock);
}

static int i2c_adapter_trylock_bus(struct i2c_adapter *adap, unsigned int flags)
{
    (void)flags;
    return rt_mutex_trylock(&adap->bus_lock);
}

static void i2c_adapter_unlock_bus(struct i2c_adapter *adap, unsigned int flags)
{
    (void)flags;
    rt_mutex_unlock(&adap->bus_lock);
}

static const struct i2c_lock_operations i2c_adapter_lock_ops = {
    .lock_bus = i2c_adapter_lock_bus, .trylock_bus = i2c_adapter_trylock_bus,
    .unlock_bus = i2c_adapter_unlock_bus,
};

static int add_adapter(struct i2c_adapter *adap, int nr)
{
    if (!adap->name[0] || !adap->algo || !adap->algo->functionality ||
        (!adap->algo->xfer && !adap->algo->smbus_xfer) ||
        nr < -1 || nr == INT32_MAX || device_is_registered(&adap->dev))
        return -EINVAL;
    unsigned long flags;
    spin_lock_irqsave(&adapter_lock, flags);
    int ret = idr_alloc(&adapters, NULL, nr < 0 ? 0 : nr, nr < 0 ? 0 : nr + 1, GFP_ATOMIC);
    spin_unlock_irqrestore(&adapter_lock, flags);
    if (ret < 0) return ret == -ENOSPC && nr >= 0 ? -EBUSY : ret;
    adap->nr = ret;
    if (!adap->lock_ops) adap->lock_ops = &i2c_adapter_lock_ops;
    if (adap->timeout <= 0) adap->timeout = HZ;
    adap->locked_flags = 0;
    rt_mutex_init(&adap->bus_lock);
    rt_mutex_init(&adap->mux_lock);
    mutex_init(&adap->userspace_clients_lock);
    INIT_LIST_HEAD(&adap->userspace_clients);
    bitmap_zero(adap->addrs_in_instantiation, 128);
    init_completion(&adap->dev_released);
    device_initialize(&adap->dev);
    adap->dev.bus = &i2c_bus_type;
    adap->dev.type = &i2c_adapter_type;
    pm_runtime_no_callbacks(&adap->dev);
    ret = dev_set_name(&adap->dev, "i2c-%d", adap->nr);
    if (!ret) ret = i2c_setup_host_notify_irq_domain(adap);
    if (!ret) ret = device_add(&adap->dev);
    spin_lock_irqsave(&adapter_lock, flags);
    if (ret) idr_remove(&adapters, adap->nr);
    else idr_replace(&adapters, adap, adap->nr);
    spin_unlock_irqrestore(&adapter_lock, flags);
    if (ret) {
        i2c_host_notify_irq_teardown(adap);
        put_device(&adap->dev);
        return ret;
    }
    pm_runtime_enable(&adap->dev);
#ifdef CONFIG_ACPI_I2C_OPREGION
    i2c_acpi_install_space_handler(adap);
#endif
#ifdef CONFIG_ACPI
    i2c_acpi_register_devices(adap);
#endif
    return 0;
}

static void devm_i2c_del_adapter(void *data) { i2c_del_adapter(data); }

int devm_i2c_add_adapter(struct device *dev, struct i2c_adapter *adap)
{
    int ret = i2c_add_adapter(adap);
    return ret ? ret : devm_add_action_or_reset(dev, devm_i2c_del_adapter, adap);
}
EXPORT_SYMBOL_GPL(devm_i2c_add_adapter);

int i2c_add_adapter(struct i2c_adapter *adap)
{
    return add_adapter(adap, -1);
}
EXPORT_SYMBOL(i2c_add_adapter);

int i2c_add_numbered_adapter(struct i2c_adapter *adap)
{
    return add_adapter(adap, adap->nr);
}
EXPORT_SYMBOL(i2c_add_numbered_adapter);

struct i2c_adapter *i2c_get_adapter(int nr)
{
    unsigned long flags;
    spin_lock_irqsave(&adapter_lock, flags);
    struct i2c_adapter *adap = idr_find(&adapters, nr);
    if (!adap || !device_is_registered(&adap->dev) || !try_module_get(adap->owner))
        adap = NULL;
    else
        get_device(&adap->dev);
    spin_unlock_irqrestore(&adapter_lock, flags);
    return adap;
}
EXPORT_SYMBOL(i2c_get_adapter);

void i2c_put_adapter(struct i2c_adapter *adap)
{
    struct module *owner = adap->owner;
    put_device(&adap->dev);
    module_put(owner);
}
EXPORT_SYMBOL(i2c_put_adapter);

static int i2c_check_addr_busy(struct device *dev, void *data)
{
    struct i2c_client *other = i2c_verify_client(dev);
    const struct i2c_board_info *info = data;
    return other && other->addr == info->addr &&
           !((other->flags ^ info->flags) & (I2C_CLIENT_TEN | I2C_CLIENT_SLAVE)) ? -EBUSY : 0;
}

static int i2c_dev_set_name(struct i2c_client *client, const struct i2c_board_info *info)
{
    if (info->dev_name) return dev_set_name(&client->dev, "i2c-%s", info->dev_name);
#ifdef CONFIG_ACPI
    struct acpi_device *adev = ACPI_COMPANION(&client->dev);
    if (adev) return dev_set_name(&client->dev, "i2c-%s", acpi_dev_name(adev));
#endif
    unsigned int addr = client->addr;
    if (client->flags & I2C_CLIENT_TEN) addr |= 0xa000;
    if (client->flags & I2C_CLIENT_SLAVE) addr |= 0x1000;
    return dev_set_name(&client->dev, "%d-%04x", client->adapter->nr, addr);
}

/** @brief Register one I2C slave and let the bus match and probe its driver.
 *
 * Reserve the 7-bit address before probing. A driver may create secondary
 * clients on the same adapter, so no bus transfer lock spans device_add().
 */
struct i2c_client *i2c_new_client_device(struct i2c_adapter *adap, const struct i2c_board_info *info)
{
    if (!info || !info->type[0] || !memchr(info->type, 0, I2C_NAME_SIZE)) return ERR_PTR(-EINVAL);
    bool ten = !!(info->flags & I2C_CLIENT_TEN);
    if (ten ? info->addr > 0x3ff : !info->addr || info->addr > 0x7f) return ERR_PTR(-EINVAL);
    unsigned long state;
    spin_lock_irqsave(&adapter_lock, state);
    bool present = idr_find(&adapters, adap->nr) == adap && get_device(&adap->dev);
    spin_unlock_irqrestore(&adapter_lock, state);
    if (!present) return ERR_PTR(-ENODEV);
    if (!ten && test_and_set_bit(info->addr, adap->addrs_in_instantiation)) {
        put_device(&adap->dev);
        return ERR_PTR(-EBUSY);
    }
    int ret = device_for_each_child(&adap->dev, (void *)info, i2c_check_addr_busy);
    struct i2c_client *client = NULL;
    if (ret) goto put_adapter;
    client = kzalloc(sizeof(*client), GFP_KERNEL);
    if (!client) {
        ret = -ENOMEM;
        goto put_adapter;
    }
    device_initialize(&client->dev);
    client->adapter = adap;
    client->addr = info->addr;
    client->flags = info->flags;
    client->init_irq = info->irq;
    if (!client->init_irq && info->resources && info->num_resources &&
        resource_type(info->resources) == IORESOURCE_IRQ)
        client->init_irq = info->resources[0].start;
    client->irq = client->init_irq;
    bool notify = !client->irq && (client->flags & I2C_CLIENT_HOST_NOTIFY);
    if (notify) {
        pm_runtime_get_sync(&client->adapter->dev);
        if (!(client->flags & I2C_CLIENT_TEN) && client->adapter->host_notify_domain)
            client->irq = irq_create_mapping(client->adapter->host_notify_domain, client->addr);
    }
    memcpy(client->name, info->type, sizeof(client->name));
    INIT_LIST_HEAD(&client->detected);
    client->dev.bus = &i2c_bus_type;
    client->dev.type = &i2c_client_type;
    client->dev.parent = &adap->dev;
    client->dev.platform_data = info->platform_data;
    device_set_node(&client->dev, info->fwnode);
    ret = i2c_dev_set_name(client, info);
    bool attached = false;
    if (!ret && info->swnode) {
        ret = device_add_software_node(&client->dev, info->swnode);
        attached = !ret;
    }
    if (!ret) ret = device_add(&client->dev);
    if (!ret) {
        spin_lock_irqsave(&adapter_lock, state);
        present = idr_find(&adapters, adap->nr) == adap;
        spin_unlock_irqrestore(&adapter_lock, state);
        if (!present) {
            device_del(&client->dev);
            ret = -ENODEV;
        }
    }
    if (ret && attached) device_remove_software_node(&client->dev);
put_adapter:
    if (!ten) clear_bit(info->addr, adap->addrs_in_instantiation);
    if (!ret) return client;
    if (client) put_device(&client->dev);
    else put_device(&adap->dev);
    return ERR_PTR(ret);
}
EXPORT_SYMBOL(i2c_new_client_device);

void i2c_unregister_device(struct i2c_client *client)
{
    if (IS_ERR_OR_NULL(client)) return;
    device_del(&client->dev);
    device_remove_software_node(&client->dev);
    put_device(&client->dev);
}
EXPORT_SYMBOL(i2c_unregister_device);

static int i2c_unregister_client(struct device *dev, void *unused)
{
    (void)unused;
    i2c_unregister_device(i2c_verify_client(dev));
    return 0;
}

void i2c_del_adapter(struct i2c_adapter *adap)
{
    unsigned long flags;
    spin_lock_irqsave(&adapter_lock, flags);
    if (idr_find(&adapters, adap->nr) != adap) {
        spin_unlock_irqrestore(&adapter_lock, flags);
        return;
    }
    idr_remove(&adapters, adap->nr);
    spin_unlock_irqrestore(&adapter_lock, flags);
#ifdef CONFIG_ACPI_I2C_OPREGION
    i2c_acpi_remove_space_handler(adap);
#endif
    /* Drivers can issue their final transfers until all clients are gone. */
    device_for_each_child_reverse(&adap->dev, NULL, i2c_unregister_client);
    i2c_mark_adapter_suspended(adap);
    pm_runtime_disable(&adap->dev);
    i2c_host_notify_irq_teardown(adap);
    device_unregister(&adap->dev);
    wait_for_completion(&adap->dev_released);
}
EXPORT_SYMBOL(i2c_del_adapter);

static int i2c_check_for_quirks(const struct i2c_adapter_quirks *q, struct i2c_msg *msgs, int num)
{
    bool combined = (q->flags & I2C_AQ_COMB) && num == 2;
    if ((q->flags & I2C_AQ_COMB) ? num > 2 : q->max_num_msgs && num > q->max_num_msgs)
        return -EOPNOTSUPP;
    if (combined) {
        if ((q->flags & I2C_AQ_COMB_WRITE_FIRST) && (msgs[0].flags & I2C_M_RD)) return -EOPNOTSUPP;
        if ((q->flags & I2C_AQ_COMB_READ_SECOND) && !(msgs[1].flags & I2C_M_RD)) return -EOPNOTSUPP;
        if ((q->flags & I2C_AQ_COMB_SAME_ADDR) && msgs[0].addr != msgs[1].addr) return -EOPNOTSUPP;
    }
    for (int i = 0; i < num; ++i) {
        bool read = msgs[i].flags & I2C_M_RD;
        unsigned int max_len = read ? q->max_read_len : q->max_write_len;
        if (combined) max_len = i ? q->max_comb_2nd_msg_len : q->max_comb_1st_msg_len;
        if (max_len && msgs[i].len > max_len) return -EOPNOTSUPP;
        if (!msgs[i].len && (q->flags & (read ? I2C_AQ_NO_ZERO_LEN_READ : I2C_AQ_NO_ZERO_LEN_WRITE)))
            return -EOPNOTSUPP;
    }
    return 0;
}

int __i2c_transfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
    if (!adap->algo->xfer) return -EOPNOTSUPP;
    int suspended = __i2c_check_suspended(adap);
    if (suspended) return suspended;
    if (!msgs || num < 1)
        return -EINVAL;
    for (int i = 0; i < num; ++i)
        if (msgs[i].len && !msgs[i].buf)
            return -EINVAL;
    if (adap->quirks) {
        int ret = i2c_check_for_quirks(adap->quirks, msgs, num);
        if (ret) return ret;
    }
    int (*xfer)(struct i2c_adapter *, struct i2c_msg *, int) = adap->algo->xfer;
    if (i2c_in_atomic_xfer_mode() && adap->algo->xfer_atomic) xfer = adap->algo->xfer_atomic;
    unsigned long limit = jiffies + adap->timeout;
    for (int attempt = 0; ; ++attempt) {
        int ret = xfer(adap, msgs, num);
        if (ret != -EAGAIN || attempt >= adap->retries || time_after(jiffies, limit))
            return ret;
    }
}
EXPORT_SYMBOL(__i2c_transfer);

int i2c_transfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
    int ret = __i2c_lock_bus_helper(adap);
    if (ret) return ret;
    ret = __i2c_transfer(adap, msgs, num);
    i2c_unlock_bus(adap, I2C_LOCK_SEGMENT);
    return ret;
}
EXPORT_SYMBOL(i2c_transfer);

int i2c_transfer_buffer_flags(const struct i2c_client *client, char *buf, int count, u16 flags)
{
    if (count < 0 || count > UINT16_MAX)
        return -EINVAL;
    struct i2c_msg msg = { .addr = client->addr, .flags = flags | (client->flags & I2C_M_TEN),
                           .len = count, .buf = (u8 *)buf };
    int ret = i2c_transfer(client->adapter, &msg, 1);
    return ret == 1 ? count : ret;
}
EXPORT_SYMBOL(i2c_transfer_buffer_flags);

static void i2c_parse_timing(struct device *dev, const char *name, u32 *out, u32 def, bool defaults)
{
    u32 value;
    if (!device_property_read_u32(dev, name, &value)) *out = value;
    else if (defaults) *out = def;
}

/** @brief Read firmware timing limits in nanoseconds and frequency in Hz. */
void i2c_parse_fw_timings(struct device *dev, struct i2c_timings *t, bool defaults)
{
    i2c_parse_timing(dev, "clock-frequency", &t->bus_freq_hz, I2C_MAX_STANDARD_MODE_FREQ, defaults);
    u32 fall = t->bus_freq_hz <= I2C_MAX_FAST_MODE_FREQ ? 300 : 120;
    u32 rise = t->bus_freq_hz <= I2C_MAX_STANDARD_MODE_FREQ ? 1000 : fall;
    i2c_parse_timing(dev, "i2c-scl-rising-time-ns", &t->scl_rise_ns, rise, defaults);
    i2c_parse_timing(dev, "i2c-scl-falling-time-ns", &t->scl_fall_ns, fall, defaults);
    i2c_parse_timing(dev, "i2c-scl-internal-delay-ns", &t->scl_int_delay_ns, 0, defaults);
    i2c_parse_timing(dev, "i2c-sda-falling-time-ns", &t->sda_fall_ns, t->scl_fall_ns, defaults);
    i2c_parse_timing(dev, "i2c-sda-hold-time-ns", &t->sda_hold_ns, 0, defaults);
    i2c_parse_timing(dev, "i2c-digital-filter-width-ns", &t->digital_filter_width_ns, 0, defaults);
    i2c_parse_timing(dev, "i2c-analog-filter-cutoff-frequency", &t->analog_filter_cutoff_freq_hz, 0,
                     defaults);
}
EXPORT_SYMBOL_GPL(i2c_parse_fw_timings);

u8 *i2c_get_dma_safe_msg_buf(struct i2c_msg *msg, unsigned int threshold)
{
    if (msg->len < threshold || !msg->len) return NULL;
    if (msg->flags & I2C_M_DMA_SAFE) return msg->buf;
    if (msg->flags & I2C_M_RD) return kzalloc(msg->len, GFP_KERNEL);
    return kmemdup(msg->buf, msg->len, GFP_KERNEL);
}
EXPORT_SYMBOL_GPL(i2c_get_dma_safe_msg_buf);

void i2c_put_dma_safe_msg_buf(u8 *buf, struct i2c_msg *msg, bool xferred)
{
    if (!buf || buf == msg->buf) return;
    if (xferred && (msg->flags & I2C_M_RD)) memcpy(msg->buf, buf, msg->len);
    kfree(buf);
}
EXPORT_SYMBOL_GPL(i2c_put_dma_safe_msg_buf);

int i2c_for_each_dev(void *data, int (*fn)(struct device *, void *))
{
    return bus_for_each_dev(&i2c_bus_type, NULL, data, fn);
}
EXPORT_SYMBOL_GPL(i2c_for_each_dev);

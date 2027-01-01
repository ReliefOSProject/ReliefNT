/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/console.h>
#include <reliefnt/kthread.h>
#include <reliefnt/time.h>
#include <uacpi/acpi.h>
#include <uacpi/event.h>
#include <uacpi/internal/context.h>
#include <uacpi/internal/mutex.h>
#include <uacpi/namespace.h>
#include <uacpi/opregion.h>
#include <uacpi/resources.h>
#include <uacpi/tables.h>
#include <uacpi/utilities.h>
#include "../../arch/x86_64/port.h"
#include "internal.h"

enum {
    EC_OUTPUT_FULL = 1u << 0,
    EC_INPUT_FULL = 1u << 1,
    EC_SCI_PENDING = 1u << 5,
    EC_READ = 0x80,
    EC_WRITE = 0x81,
    EC_QUERY = 0x84,
};

struct acpi_ec {
    uacpi_namespace_node *node;
    uint16_t data, control, gpe;
    bool global_lock, valid_gpe, gpe_enabled, pending;
};

static struct acpi_ec controllers[4];
static unsigned controller_count;

/* A single BSP thread issues EC transactions. Honor the EC's _GLK requirement
 * without retaking the global lock on AML fields whose Lock rule already holds it. */
static uacpi_status ec_wait(const struct acpi_ec *ec, uint8_t mask, uint8_t wanted,
                             uint64_t deadline)
{
    for (unsigned attempt = 0; time_uptime_us() < deadline; ++attempt) {
        uint8_t status = x86_64_inb(ec->control);
        if (status == UINT8_MAX)
            return UACPI_STATUS_NOT_FOUND;
        if ((status & mask) == wanted)
            return UACPI_STATUS_OK;
        if (attempt < 40)
            acpi_delay_us(25);
        else if (kthread_sleep_until(time_ticks() + 1))
            break;
    }
    return UACPI_STATUS_HARDWARE_TIMEOUT;
}

static uacpi_status ec_command(const struct acpi_ec *ec, uint8_t command,
                                uint8_t address, uint8_t *data)
{
    const bool take_lock = ec->global_lock &&
        !uacpi_this_thread_owns_aml_mutex(g_uacpi_rt_ctx.global_lock_mutex);
    uacpi_u32 sequence = 0;
    if (take_lock) {
        uacpi_status error = uacpi_acquire_global_lock(1, &sequence);
        if (error != UACPI_STATUS_OK)
            return error;
    }
    uint64_t deadline = time_uptime_us() + 500000;
    uacpi_status rc = ec_wait(ec, EC_INPUT_FULL, 0, deadline);
    if (rc != UACPI_STATUS_OK)
        goto out;
    /* Discard a response left by an incomplete previous transaction. */
    if (x86_64_inb(ec->control) & EC_OUTPUT_FULL)
        (void)x86_64_inb(ec->data);
    x86_64_outb(command, ec->control);
    if (command != EC_QUERY) {
        rc = ec_wait(ec, EC_INPUT_FULL, 0, deadline);
        if (rc != UACPI_STATUS_OK)
            goto out;
        x86_64_outb(address, ec->data);
    }
    if (command == EC_WRITE) {
        rc = ec_wait(ec, EC_INPUT_FULL, 0, deadline);
        if (rc != UACPI_STATUS_OK)
            goto out;
        x86_64_outb(*data, ec->data);
        rc = ec_wait(ec, EC_INPUT_FULL, 0, deadline);
    } else {
        rc = ec_wait(ec, EC_OUTPUT_FULL, EC_OUTPUT_FULL, deadline);
        if (rc == UACPI_STATUS_OK)
            *data = x86_64_inb(ec->data);
    }
out:
    if (take_lock)
        uacpi_release_global_lock(sequence);
    return rc;
}

static uacpi_status ec_region(uacpi_region_op op, uacpi_handle data)
{
    if (op == UACPI_REGION_OP_ATTACH) {
        uacpi_region_attach_data *attach = data;
        if (attach->generic_info.base >= 256 ||
            attach->generic_info.length > 256 - attach->generic_info.base)
            return UACPI_STATUS_INVALID_ARGUMENT;
        return UACPI_STATUS_OK;
    }
    if (op == UACPI_REGION_OP_DETACH)
        return UACPI_STATUS_OK;
    const bool write = op == UACPI_REGION_OP_WRITE;
    if (!write && op != UACPI_REGION_OP_READ)
        return UACPI_STATUS_UNIMPLEMENTED;

    uacpi_region_rw_data *access = data;
    if (access->offset >= 256 || !access->byte_width || access->byte_width > sizeof(access->value) ||
        access->byte_width > 256 - access->offset)
        return UACPI_STATUS_INVALID_ARGUMENT;
    uint64_t value = 0;
    for (unsigned i = 0; i < access->byte_width; ++i) {
        uint8_t byte = write ? (access->value >> (8 * i)) : 0;
        uacpi_status rc = ec_command(access->handler_context, write ? EC_WRITE : EC_READ,
                                     access->offset + i, &byte);
        if (rc != UACPI_STATUS_OK)
            return rc;
        value |= (uint64_t)byte << (8 * i);
    }
    if (!write)
        access->value = value;
    return UACPI_STATUS_OK;
}

static uacpi_interrupt_ret ec_gpe(uacpi_handle context, uacpi_namespace_node *device, uacpi_u16 gpe)
{
    (void)device;
    (void)gpe;
    struct acpi_ec *ec = context;
    __atomic_store_n(&ec->pending, true, __ATOMIC_RELAXED);
    acpi_power_wake();
    return UACPI_INTERRUPT_HANDLED;
}

static void install_ec(struct acpi_ec ec)
{
    if (!ec.data || !ec.control || ec.data == ec.control)
        return;
    for (unsigned i = 0; i < controller_count; ++i) {
        struct acpi_ec *existing = &controllers[i];
        if (existing->data == ec.data && existing->control == ec.control) {
            /* An ECDT controller may only acquire its AML node after loading. */
            if (!existing->node && ec.node) {
                existing->node = ec.node;
                existing->global_lock = ec.global_lock;
            }
            return;
        }
        if (existing->data == ec.data || existing->control == ec.control ||
            existing->data == ec.control || existing->control == ec.data)
            return;
    }
    uacpi_namespace_node *scope = controller_count ? ec.node : uacpi_namespace_root();
    if (controller_count == sizeof(controllers) / sizeof(controllers[0]) || !scope)
        return;

    struct acpi_ec *controller = &controllers[controller_count];
    *controller = ec;
    uacpi_status rc = uacpi_install_address_space_handler(
        scope, UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER, ec_region, controller);
    if (rc == UACPI_STATUS_OK)
        ++controller_count;
}

struct ec_ports {
    uint16_t port[2];
    unsigned count;
};

static uacpi_iteration_decision ec_port(void *context, uacpi_resource *resource)
{
    struct ec_ports *ports = context;
    uint16_t address;
    if (resource->type == UACPI_RESOURCE_TYPE_IO && resource->io.length == 1 &&
        resource->io.minimum == resource->io.maximum)
        address = resource->io.minimum;
    else if (resource->type == UACPI_RESOURCE_TYPE_FIXED_IO && resource->fixed_io.length == 1)
        address = resource->fixed_io.address;
    else
        return UACPI_ITERATION_DECISION_CONTINUE;
    ports->port[ports->count++] = address;
    return ports->count == 2 ? UACPI_ITERATION_DECISION_BREAK : UACPI_ITERATION_DECISION_CONTINUE;
}

static bool ec_global_lock(uacpi_namespace_node *node)
{
    uint64_t value;
    return node && uacpi_eval_simple_integer(node, "_GLK", &value) == UACPI_STATUS_OK && value;
}

static uacpi_iteration_decision ec_device(void *unused, uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)unused;
    (void)depth;
    static const char *const ids[] = {"PNP0C09", NULL};
    /* A boot EC's own _STA can depend on the space handler being installed. */
    if (!uacpi_device_matches_pnp_id(node, ids))
        return UACPI_ITERATION_DECISION_CONTINUE;
    struct ec_ports ports = {0};
    if (uacpi_for_each_device_resource(node, "_CRS", ec_port, &ports) != UACPI_STATUS_OK ||
        ports.count != 2)
        return UACPI_ITERATION_DECISION_CONTINUE;
    uint64_t gpe = 0;
    bool valid_gpe = uacpi_eval_simple_integer(node, "_GPE", &gpe) == UACPI_STATUS_OK &&
                     gpe <= UINT8_MAX;
    install_ec((struct acpi_ec){
        .node = node, .data = ports.port[0], .control = ports.port[1],
        .gpe = gpe, .valid_gpe = valid_gpe, .global_lock = ec_global_lock(node),
    });
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static uint16_t ecdt_port(const struct acpi_gas gas)
{
    if (gas.address_space_id != UACPI_ADDRESS_SPACE_SYSTEM_IO ||
        gas.register_bit_width != 8 || gas.register_bit_offset || gas.address > UINT16_MAX ||
        (gas.access_size && gas.access_size != ACPI_ACCESS_BYTE))
        return 0;
    return gas.address;
}

static void install_ecdt(bool resolve_node)
{
    uacpi_table table;
    if (uacpi_table_find_by_signature("ECDT", &table) == UACPI_STATUS_OK) {
        const struct acpi_ecdt *ecdt = table.ptr;
        if (ecdt->hdr.length > sizeof(*ecdt)) {
            uacpi_namespace_node *node = NULL;
            const size_t length = ecdt->hdr.length - sizeof(*ecdt);
            if (resolve_node) {
                for (size_t i = 0; i < length; ++i) {
                    if (!ecdt->ec_id[i]) {
                        uacpi_namespace_node_find(NULL, ecdt->ec_id, &node);
                        break;
                    }
                }
            }
            install_ec((struct acpi_ec){
                .node = node, .data = ecdt_port(ecdt->ec_data),
                .control = ecdt_port(ecdt->ec_control), .gpe = ecdt->gpe_bit,
                .valid_gpe = true, .global_lock = ec_global_lock(node),
            });
        }
        uacpi_table_unref(&table);
    }
}

void acpi_ec_probe_boot(void)
{
    /* ECDT ports are usable by AML while the namespace is still loading. */
    install_ecdt(false);
}

void acpi_ec_install(void)
{
    bool boot_ec = controller_count != 0;
    if (boot_ec)
        install_ecdt(true);
    uacpi_namespace_for_each_child(uacpi_namespace_root(), ec_device, NULL,
                                  UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY, NULL);
    /* The early handler was installed before AML defined its _REG methods. */
    if (boot_ec)
        uacpi_reg_all_opregions(uacpi_namespace_root(), UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER);

    for (unsigned i = 0; i < controller_count; ++i) {
        struct acpi_ec *controller = &controllers[i];
        if (!controller->valid_gpe ||
            uacpi_install_gpe_handler(NULL, controller->gpe, UACPI_GPE_TRIGGERING_EDGE,
                                      ec_gpe, controller) != UACPI_STATUS_OK)
            continue;
        if (uacpi_enable_gpe(NULL, controller->gpe) == UACPI_STATUS_OK)
            controller->gpe_enabled = true;
        else
            uacpi_uninstall_gpe_handler(NULL, controller->gpe, ec_gpe);
    }
    if (controller_count)
        console_info("[acpi] embedded controllers=%u\n", controller_count);
}

bool acpi_ec_present(void)
{
    return controller_count != 0;
}

void acpi_ec_service(void)
{
    static const char hex[] = "0123456789ABCDEF";
    for (unsigned i = 0; i < controller_count; ++i) {
        struct acpi_ec *ec = &controllers[i];
        bool pending = __atomic_exchange_n(&ec->pending, false, __ATOMIC_RELAXED);
        for (unsigned events = 0; events < 8; ++events) {
            uint8_t status = x86_64_inb(ec->control);
            if (status == UINT8_MAX || !(status & EC_SCI_PENDING))
                break;
            uint8_t value;
            if (ec_command(ec, EC_QUERY, 0, &value) != UACPI_STATUS_OK || !value)
                break;
            char method[] = {'_', 'Q', hex[value >> 4], hex[value & 15], 0};
            if (ec->node)
                uacpi_execute_simple(ec->node, method);
        }
        if (pending && ec->gpe_enabled)
            uacpi_finish_handling_gpe(NULL, ec->gpe);
    }
}

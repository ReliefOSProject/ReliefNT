#include <reliefnt/console.h>
#include <reliefnt/framebuffer.h>
#include <reliefnt/input.h>
#include <reliefnt/pci.h>
#include <reliefnt/time.h>
#include <reliefnt/usb.h>
#include <reliefnt/usb_hid.h>
#include <reliefnt/driver_module.h>
#include <linux/errno.h>

#include "../../../arch/x86_64/port.h"

#define UHCI_PCI_CLASS 0x0cu
#define UHCI_PCI_SUBCLASS 0x03u
#define UHCI_PCI_PROGIF 0x00u

#define USB_UHCI_MAX_CONTROLLERS 4u
#define USB_UHCI_MAX_HID 8u
#define USB_UHCI_MAX_PORTS 2u
#define USB_UHCI_MAX_CONFIG 512u
#define USB_UHCI_MAX_CONTROL_TDS (USB_UHCI_MAX_CONFIG / 8u + 2u)
#define USB_UHCI_MAX_HID_TDS 8u
#define USB_UHCI_QH_COUNT (USB_UHCI_MAX_HID + 2u)
#define USB_UHCI_FRAME_COUNT 1024u
#define USB_UHCI_MAX_HUB_PORTS 8u
#define USB_UHCI_MAX_HUB_DEPTH 1u

#define UHCI_REG_CMD 0x00u
#define UHCI_REG_STATUS 0x02u
#define UHCI_REG_INTR 0x04u
#define UHCI_REG_FRNUM 0x06u
#define UHCI_REG_FLBASEADD 0x08u
#define UHCI_REG_SOFMOD 0x0cu
#define UHCI_REG_PORTSC1 0x10u

#define UHCI_CMD_RUN 0x0001u
#define UHCI_CMD_HCRESET 0x0002u
#define UHCI_CMD_CONFIGURE 0x0040u
#define UHCI_CMD_MAX_PACKET_64 0x0080u
#define UHCI_STATUS_HALTED 0x0020u

#define UHCI_PORT_CONNECT 0x0001u
#define UHCI_PORT_CONNECT_CHANGE 0x0002u
#define UHCI_PORT_ENABLE 0x0004u
#define UHCI_PORT_ENABLE_CHANGE 0x0008u
#define UHCI_PORT_LOW_SPEED 0x0100u
#define UHCI_PORT_RESET 0x0200u

#define UHCI_LINK_TERMINATE 0x00000001u
#define UHCI_LINK_QH 0x00000002u

#define UHCI_TD_ACTIVE (1u << 23)
#define UHCI_TD_INTERRUPT (1u << 24)
#define UHCI_TD_LOW_SPEED (1u << 26)
#define UHCI_TD_ERROR_COUNT (3u << 27)
#define UHCI_TD_STALLED (1u << 22)
#define UHCI_TD_FATAL ((1u << 17) | (1u << 18) | (1u << 20) | \
                      (1u << 21) | UHCI_TD_STALLED)

#define UHCI_PID_OUT 0xe1u
#define UHCI_PID_IN 0x69u
#define UHCI_PID_SETUP 0x2du

#define USB_REQ_GET_STATUS 0x00u
#define USB_REQ_CLEAR_FEATURE 0x01u
#define USB_REQ_SET_FEATURE 0x03u
#define USB_REQ_GET_DESCRIPTOR 0x06u
#define USB_REQ_SET_ADDRESS 0x05u
#define USB_REQ_SET_CONFIGURATION 0x09u
#define USB_REQ_SET_IDLE 0x0au
#define USB_REQ_SET_PROTOCOL 0x0bu
#define USB_DESC_DEVICE 0x01u
#define USB_DESC_CONFIGURATION 0x02u
#define USB_DESC_HUB 0x29u

#define USB_CLASS_HID 0x03u
#define USB_CLASS_HUB 0x09u
#define USB_HID_SUBCLASS_BOOT 0x01u
#define USB_HID_PROTOCOL_KEYBOARD 0x01u
#define USB_HID_PROTOCOL_MOUSE 0x02u
#define USB_EP_INTERRUPT 0x03u

#define USB_HUB_PORT_CONNECTION 0x0001u
#define USB_HUB_PORT_ENABLE 0x0002u
#define USB_HUB_PORT_LOW_SPEED 0x0100u
#define USB_HUB_PORT_POWER 8u
#define USB_HUB_PORT_RESET 4u
#define USB_HUB_C_PORT_CONNECTION 16u
#define USB_HUB_C_PORT_ENABLE 17u
#define USB_HUB_C_PORT_RESET 20u

struct __attribute__((packed, aligned(16))) uhci_td {
    volatile uint32_t link;
    volatile uint32_t status;
    volatile uint32_t token;
    volatile uint32_t buffer;
    volatile uint32_t reserved[4];
};

struct __attribute__((packed, aligned(16))) uhci_qh {
    volatile uint32_t link;
    volatile uint32_t element;
    volatile uint32_t reserved[2];
};

struct usb_hid_device {
    uint8_t used;
    uint8_t keyboard;
    uint8_t mouse;
    uint8_t controller;
    uint8_t address;
    uint8_t low_speed;
    uint8_t interface_number;
    uint8_t endpoint;
    uint16_t max_packet;
    uint8_t qh_index;
    uint8_t td_index;
    uint8_t data_toggle;
    struct usb_hid_state input;
};

/* Every address placed on the UHCI bus belongs to this contiguous masked run.
 * CPU-only controller/HID metadata remains ordinary module data. */
struct uhci_dma {
    uint32_t frame_list[USB_UHCI_FRAME_COUNT] __attribute__((aligned(4096)));
    struct uhci_qh qhs[USB_UHCI_QH_COUNT] __attribute__((aligned(16)));
    struct uhci_td control_tds[USB_UHCI_MAX_CONTROL_TDS] __attribute__((aligned(16)));
    struct uhci_td hid_tds[USB_UHCI_MAX_HID_TDS] __attribute__((aligned(16)));
    uint8_t control_setup[8] __attribute__((aligned(16)));
    uint8_t control_data[USB_UHCI_MAX_CONFIG] __attribute__((aligned(16)));
    uint8_t transfer_data[USB_UHCI_MAX_CONFIG] __attribute__((aligned(16)));
    uint8_t hid_reports[USB_UHCI_MAX_HID][64] __attribute__((aligned(16)));
};

struct uhci_controller {
    uint16_t io_base;
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    uint8_t port_count;
    uint8_t ready;
    uint8_t qh_count;
    uint8_t qh_tail;
    uint8_t next_address;
    uint8_t control_failed;
    uint8_t port_work;
    uint64_t dma_phys;
    struct uhci_dma *dma;
    struct usb_host *host;
};

static const struct reliefos_driver_kernel_api *kernel_api;
static struct uhci_controller uhci_controllers[USB_UHCI_MAX_CONTROLLERS];
static struct usb_hid_device usb_hid_devices[USB_UHCI_MAX_CONTROLLERS][USB_UHCI_MAX_HID];

/** @brief Translate only bytes of explicitly owned UHCI DMA runs.
 * @param ptr CPU alias inside a live controller backing object.
 * @return Exact 32-bit bus address, or zero for stack/module/unrelated memory.
 * IRQ/task context; caller retains the controller's DMA and callback ownership.
 */
static uint32_t usb_phys(const void *ptr)
{
    uintptr_t address=(uintptr_t)ptr;
    for(unsigned i=0;i<USB_UHCI_MAX_CONTROLLERS;++i) {
        const struct uhci_controller *controller=&uhci_controllers[i];
        uintptr_t base=(uintptr_t)controller->dma;
        if(base && address>=base && address-base<sizeof(*controller->dma))
            return (uint32_t)(controller->dma_phys+(address-base));
    }
    return 0;
}

static void usb_memzero(void *ptr, uint32_t length)
{
    uint8_t *bytes = (uint8_t *)ptr;
    while (ptr && length--) {
        *bytes++ = 0;
    }
}

static void usb_memcpy(void *dst, const void *src, uint32_t length)
{
    uint8_t *out = (uint8_t *)dst;
    const uint8_t *in = (const uint8_t *)src;
    while (dst && src && length--) {
        *out++ = *in++;
    }
}

/** @brief Allocate one page-aligned coherent schedule inside the UHCI 32-bit mask.
 * @param controller Unpublished controller receiving exclusive DMA ownership.
 * @return Zero or negative errno, with no run retained on failure.
 * Task initialization before enabling RUN; no spinlock spans allocation.
 */
static int uhci_alloc_dma(struct uhci_controller *controller)
{
    if(!controller || controller->dma) return -EINVAL;
    uint32_t pages=(sizeof(struct uhci_dma)+4095u)/4096u;
    uint64_t physical=kernel_api->alloc_dma(pages,UINT32_MAX);
    if(!physical) return -ENOMEM;
    if((physical&4095u) || physical>UINT32_MAX-(uint64_t)pages*4096u+1u) {
        kernel_api->free_dma(physical,pages);return -EIO;
    }
    struct uhci_dma *dma=kernel_api->phys_to_virt(physical);
    if(!dma || ((uintptr_t)dma&4095u)) {
        kernel_api->free_dma(physical,pages);return -EFAULT;
    }
    usb_memzero(dma,sizeof(*dma));
    controller->dma_phys=physical;controller->dma=dma;
    return 0;
}

static void uhci_delay(uint32_t loops)
{
    while (loops--) {
        __asm__ volatile("pause");
    }
}

static uint16_t uhci_read16(const struct uhci_controller *controller, uint16_t offset)
{
    if(!controller) return 0xffffu;
#ifdef UHCI_TESTING
    return x86_64_inw((uint16_t)(controller->io_base+offset));
#else
    uint16_t value,port=(uint16_t)(controller->io_base+offset);
    __asm__ volatile("inw %1,%0" : "=a"(value) : "Nd"(port));
    return value;
#endif
}

static void uhci_write16(const struct uhci_controller *controller, uint16_t offset,
                         uint16_t value)
{
    if (controller) {
#ifdef UHCI_TESTING
        x86_64_outw(value, (uint16_t)(controller->io_base + offset));
#else
        uint16_t port=(uint16_t)(controller->io_base+offset);
        __asm__ volatile("outw %0,%1" :: "a"(value),"Nd"(port));
#endif
    }
}

static void uhci_write32(const struct uhci_controller *controller, uint16_t offset,
                         uint32_t value)
{
    if (controller) {
#ifdef UHCI_TESTING
        x86_64_outl(value, (uint16_t)(controller->io_base + offset));
#else
        uint16_t port=(uint16_t)(controller->io_base+offset);
        __asm__ volatile("outl %0,%1" :: "a"(value),"Nd"(port));
#endif
    }
}

static void uhci_schedule_init(uint32_t controller_id)
{
    struct uhci_controller *controller = &uhci_controllers[controller_id];
    struct uhci_qh *head = &uhci_controllers[controller_id].dma->qhs[0];
    struct uhci_qh *control = &uhci_controllers[controller_id].dma->qhs[1];
    usb_memzero(uhci_controllers[controller_id].dma->qhs, sizeof(uhci_controllers[controller_id].dma->qhs));
    head->link = usb_phys(control) | UHCI_LINK_QH;
    head->element = UHCI_LINK_TERMINATE;
    control->link = usb_phys(head) | UHCI_LINK_QH;
    control->element = UHCI_LINK_TERMINATE;
    controller->qh_count = 2;
    controller->qh_tail = 1;
    for (uint32_t frame = 0; frame < USB_UHCI_FRAME_COUNT; ++frame) {
        uhci_controllers[controller_id].dma->frame_list[frame] = usb_phys(head) | UHCI_LINK_QH;
    }
    uhci_write32(controller, UHCI_REG_FLBASEADD, usb_phys(uhci_controllers[controller_id].dma->frame_list));
    uhci_write16(controller, UHCI_REG_FRNUM, 0);
}

static int uhci_schedule_add(uint32_t controller_id, uint8_t qh_index)
{
    struct uhci_controller *controller = &uhci_controllers[controller_id];
    struct uhci_qh *head = &uhci_controllers[controller_id].dma->qhs[0];
    struct uhci_qh *tail = &uhci_controllers[controller_id].dma->qhs[controller->qh_tail];
    struct uhci_qh *qh;
    if (qh_index < 2 || qh_index >= USB_UHCI_QH_COUNT ||
        controller->qh_count >= USB_UHCI_QH_COUNT) {
        return -1;
    }
    qh = &uhci_controllers[controller_id].dma->qhs[qh_index];
    qh->link = usb_phys(head) | UHCI_LINK_QH;
    qh->element = UHCI_LINK_TERMINATE;
    tail->link = usb_phys(qh) | UHCI_LINK_QH;
    controller->qh_tail = qh_index;
    ++controller->qh_count;
    return 0;
}

static void uhci_schedule_start(struct uhci_controller *controller)
{
    uhci_write16(controller, UHCI_REG_INTR, 0);
    uhci_write16(controller, UHCI_REG_STATUS, 0xffffu);
    uhci_write16(controller, UHCI_REG_CMD,
                 UHCI_CMD_RUN | UHCI_CMD_CONFIGURE | UHCI_CMD_MAX_PACKET_64);
}

static int uhci_reset_controller(struct uhci_controller *controller)
{
    uint16_t command;
    if (!controller || !controller->io_base) {
        return -1;
    }
    uhci_write16(controller, UHCI_REG_CMD, 0);
    uhci_delay(10000);
    command = UHCI_CMD_HCRESET;
    uhci_write16(controller, UHCI_REG_CMD, command);
    for (uint32_t spin = 0; spin < 1000000u; ++spin) {
        if ((uhci_read16(controller, UHCI_REG_CMD) & UHCI_CMD_HCRESET) == 0) {
            break;
        }
        __asm__ volatile("pause");
    }
    if (uhci_read16(controller, UHCI_REG_CMD) & UHCI_CMD_HCRESET) {
        return -1;
    }
    uhci_write16(controller, UHCI_REG_STATUS, 0xffffu);
    uhci_write16(controller, UHCI_REG_SOFMOD, 0x40u);
    uhci_schedule_init((uint32_t)(controller - uhci_controllers));
    uhci_schedule_start(controller);
    return 0;
}

static int uhci_reset_port(struct uhci_controller *controller, uint8_t port)
{
    uint16_t offset;
    uint16_t status;
    if (!controller || port >= controller->port_count) {
        return -1;
    }
    offset = (uint16_t)(UHCI_REG_PORTSC1 + port * 2u);
    status = uhci_read16(controller, offset);
    if (!(status & UHCI_PORT_CONNECT)) {
        return -2;
    }
    uhci_write16(controller, offset, (uint16_t)(status | UHCI_PORT_RESET));
    kernel_api->sleep_ms(60);
    status = uhci_read16(controller, offset);
    uhci_write16(controller, offset,
                 (uint16_t)((status & (UHCI_PORT_CONNECT | UHCI_PORT_LOW_SPEED)) |
                            UHCI_PORT_CONNECT_CHANGE | UHCI_PORT_ENABLE_CHANGE));
    kernel_api->sleep_ms(10);
    status = uhci_read16(controller, offset);
    if (!(status & UHCI_PORT_ENABLE)) {
        /* Some UHCI implementations need the enable bit written after reset. */
        uhci_write16(controller, offset, (uint16_t)(status | UHCI_PORT_ENABLE));
        kernel_api->sleep_ms(5);
        status = uhci_read16(controller, offset);
    }
    return (status & UHCI_PORT_ENABLE) ? 0 : -1;
}

static uint32_t uhci_token(uint8_t pid, uint8_t address, uint8_t endpoint,
                           uint8_t toggle, uint16_t length)
{
    uint32_t max_length = length ? (uint32_t)(length - 1u) : 0x7ffu;
    return (uint32_t)pid |
           ((uint32_t)address << 8) |
           ((uint32_t)endpoint << 15) |
           ((uint32_t)(toggle & 1u) << 19) |
           ((max_length & 0x7ffu) << 21);
}

/** @brief Wait for an owned control chain, including errors before the status TD. */
static int uhci_wait_control(struct uhci_td *tds, unsigned count)
{
    unsigned next = 0;
    for (uint32_t spin = 0; spin < 500000u; ++spin) {
#ifdef UHCI_TESTING
        extern void uhci_test_control_progress(void);
        uhci_test_control_progress();
#endif
        for (; next < count; ++next) {
            uint32_t status = tds[next].status;
            if (status & UHCI_TD_ACTIVE) break;
            if (status & UHCI_TD_STALLED) return -EPIPE;
            if (status & UHCI_TD_FATAL) return -EIO;
        }
        if (next == count) return 0;
#ifndef UHCI_TESTING
        if ((spin & 0x3ffu) == 0) {
            /* UHCI completion does not need an IRQ here; use the PIT to
             * yield while the controller advances its frame schedule. */
            __asm__ volatile("sti; hlt; cli");
        } else {
            __asm__ volatile("pause");
        }
#endif
    }
    return -ETIMEDOUT;
}

/** @brief Execute one control request using controller-owned DMA for every TD/buffer.
 * @param controller Unpublished controller whose task owns the control queue.
 * @param address USB device address. @param low_speed Low-speed bus selector.
 * @param max_packet Endpoint zero packet size (8/16/32/64).
 * @param setup Borrowed eight-byte request copied before submitting DMA.
 * @param data Borrowed CPU buffer, copied on OUT or after successful IN completion.
 * @param length Requested data bytes within the owned transfer capacity.
 * @return Zero or negative errno; no caller/stack address reaches the bus.
 * Task enumeration only, no poll registration or spinlock spans the wait.
 */
static int uhci_control_transfer(struct uhci_controller *controller, uint8_t address,
                                 uint8_t low_speed, uint8_t max_packet,
                                 const uint8_t setup[8], void *data, uint16_t length,
                                 uint32_t *received)
{
    uint32_t controller_id;
    struct uhci_qh *qh;
    struct uhci_td *tds;
    uint32_t td_count = 0;
    uint32_t data_offset = 0;
    uint8_t data_pid;
    uint8_t status_pid;
    uint8_t toggle = 0;
    if (!controller || !controller->dma || !setup || length > USB_UHCI_MAX_CONFIG ||
        (length && !data) ||
        (max_packet!=8 && max_packet!=16 && max_packet!=32 && max_packet!=64)) {
        return -EINVAL;
    }
    if(controller->control_failed) return -EIO;
    controller_id = (uint32_t)(controller - uhci_controllers);
    if (controller_id >= USB_UHCI_MAX_CONTROLLERS) {
        return -1;
    }
    qh = &uhci_controllers[controller_id].dma->qhs[1];
    tds = uhci_controllers[controller_id].dma->control_tds;
    uint8_t *transfer=controller->dma->transfer_data;
    if(setup[0]&0x80u) usb_memzero(transfer,length);
    else usb_memcpy(transfer,data,length);
    usb_memzero(tds, sizeof(uhci_controllers[controller_id].dma->control_tds));
    usb_memcpy(uhci_controllers[controller_id].dma->control_setup, setup, 8);

    if (td_count >= USB_UHCI_MAX_CONTROL_TDS) {
        return -1;
    }
    tds[td_count].status = UHCI_TD_ACTIVE | UHCI_TD_ERROR_COUNT |
                           (low_speed ? UHCI_TD_LOW_SPEED : 0);
    tds[td_count].token = uhci_token(UHCI_PID_SETUP, address, 0, 0, 8);
    tds[td_count].buffer = usb_phys(uhci_controllers[controller_id].dma->control_setup);
    ++td_count;

    if (length) {
        data_pid = (setup[0] & 0x80u) ? UHCI_PID_IN : UHCI_PID_OUT;
        status_pid = data_pid == UHCI_PID_IN ? UHCI_PID_OUT : UHCI_PID_IN;
        while (data_offset < length) {
            uint16_t chunk = (uint16_t)(length - data_offset);
            if (chunk > max_packet) {
                chunk = max_packet;
            }
            if (td_count >= USB_UHCI_MAX_CONTROL_TDS) {
                return -1;
            }
            tds[td_count].status = UHCI_TD_ACTIVE | UHCI_TD_ERROR_COUNT |
                                   (low_speed ? UHCI_TD_LOW_SPEED : 0);
            tds[td_count].token = uhci_token(data_pid, address, 0, ++toggle, chunk);
            tds[td_count].buffer = usb_phys(transfer + data_offset);
            data_offset += chunk;
            ++td_count;
        }
    } else {
        status_pid = UHCI_PID_IN;
    }

    if (td_count >= USB_UHCI_MAX_CONTROL_TDS) {
        return -1;
    }
    tds[td_count].status = UHCI_TD_ACTIVE | UHCI_TD_ERROR_COUNT |
                           (low_speed ? UHCI_TD_LOW_SPEED : 0);
    tds[td_count].token = uhci_token(status_pid, address, 0, 1, 0);
    tds[td_count].buffer = 0;
    ++td_count;

    for (uint32_t i = 0; i + 1u < td_count; ++i) {
        tds[i].link = usb_phys(&tds[i + 1u]);
    }
    tds[td_count - 1u].link = UHCI_LINK_TERMINATE;
    qh->element = usb_phys(tds);
    __asm__ volatile("mfence" ::: "memory");
    int error=uhci_wait_control(tds, td_count);
    if (error) {
        qh->element = UHCI_LINK_TERMINATE;
        if(error==-ETIMEDOUT)controller->control_failed=1;
        return error;
    }
    qh->element = UHCI_LINK_TERMINATE;
    if (received) {
        *received = 0;
        for (unsigned i = 1; i + 1 < td_count; ++i)
            *received += (tds[i].status + 1u) & 0x7ffu;
    }
    if(setup[0]&0x80u) usb_memcpy(data,transfer,length);
    return 0;
}

static void usb_setup_request(uint8_t setup[8], uint8_t request_type,
                              uint8_t request, uint16_t value, uint16_t index,
                              uint16_t length)
{
    setup[0] = request_type;
    setup[1] = request;
    setup[2] = (uint8_t)value;
    setup[3] = (uint8_t)(value >> 8);
    setup[4] = (uint8_t)index;
    setup[5] = (uint8_t)(index >> 8);
    setup[6] = (uint8_t)length;
    setup[7] = (uint8_t)(length >> 8);
}

static int usb_control_no_data(struct uhci_controller *controller, uint8_t address,
                               uint8_t low_speed, uint8_t max_packet,
                               uint8_t request_type, uint8_t request,
                               uint16_t value, uint16_t index)
{
    uint8_t setup[8];
    usb_setup_request(setup, request_type, request, value, index, 0);
    return uhci_control_transfer(controller, address, low_speed, max_packet,
                                 setup, 0, 0, NULL);
}

static int usb_control_in_type(struct uhci_controller *controller, uint8_t address,
                               uint8_t low_speed, uint8_t max_packet,
                               uint8_t request_type, uint8_t request,
                               uint16_t value, uint16_t index, void *data,
                               uint16_t length)
{
    uint8_t setup[8];
    usb_setup_request(setup, request_type, request, value, index, length);
    return uhci_control_transfer(controller, address, low_speed, max_packet,
                                 setup, data, length, NULL);
}

static int usb_control_in(struct uhci_controller *controller, uint8_t address,
                          uint8_t low_speed, uint8_t max_packet, uint8_t request,
                          uint16_t value, uint16_t index, void *data, uint16_t length)
{
    return usb_control_in_type(controller, address, low_speed, max_packet,
                               0x80u, request, value, index, data, length);
}

/** @brief Deliver UHCI boot keyboard reports through the common HID decoder. */
static void usb_hid_keyboard_report(struct usb_hid_device *device,
                                    const uint8_t *report, uint32_t length)
{ usb_hid_boot_keyboard(&device->input, report, length); }

/** @brief Deliver USB mouse coordinates with USB's positive-down Y convention. */
static void usb_hid_mouse_report(struct usb_hid_device *device,
                                 const uint8_t *report, uint32_t length)
{ usb_hid_mouse(&device->input, report, length); }

static int uhci_enumerate_device(uint32_t controller_id, uint8_t root_port,
                                 uint8_t parent_address, uint8_t parent_low_speed,
                                 uint8_t parent_max_packet, uint8_t parent_port,
                                 uint8_t hub_depth);

static int uhci_hub_reset_port(struct uhci_controller *controller,
                               uint8_t hub_address, uint8_t hub_low_speed,
                               uint8_t hub_max_packet, uint8_t port,
                               uint8_t *low_speed)
{
    uint8_t status_data[4];
    uint16_t status;
    if (!controller || !hub_address || !port || !low_speed) {
        return -1;
    }
    /* Powering an already-powered hub port is harmless; some hubs do not
     * implement the request, so only reset and status are required below. */
    (void)usb_control_no_data(controller, hub_address, hub_low_speed,
                              hub_max_packet, 0x23u, USB_REQ_SET_FEATURE,
                              USB_HUB_PORT_POWER, port);
    kernel_api->sleep_ms(20);
    if (usb_control_no_data(controller, hub_address, hub_low_speed,
                            hub_max_packet, 0x23u, USB_REQ_SET_FEATURE,
                            USB_HUB_PORT_RESET, port) < 0) {
        return -1;
    }
    kernel_api->sleep_ms(60);
    if (usb_control_in_type(controller, hub_address, hub_low_speed,
                            hub_max_packet, 0xa3u, USB_REQ_GET_STATUS, 0,
                            port, status_data, sizeof(status_data)) < 0) {
        return -1;
    }
    status = (uint16_t)status_data[0] | ((uint16_t)status_data[1] << 8);
    (void)usb_control_no_data(controller, hub_address, hub_low_speed,
                              hub_max_packet, 0x23u, USB_REQ_CLEAR_FEATURE,
                              USB_HUB_C_PORT_CONNECTION, port);
    (void)usb_control_no_data(controller, hub_address, hub_low_speed,
                              hub_max_packet, 0x23u, USB_REQ_CLEAR_FEATURE,
                              USB_HUB_C_PORT_ENABLE, port);
    (void)usb_control_no_data(controller, hub_address, hub_low_speed,
                              hub_max_packet, 0x23u, USB_REQ_CLEAR_FEATURE,
                              USB_HUB_C_PORT_RESET, port);
    if (!(status & USB_HUB_PORT_CONNECTION)) {
        return -2;
    }
    if (!(status & USB_HUB_PORT_ENABLE)) {
        return -1;
    }
    *low_speed = (uint8_t)((status & USB_HUB_PORT_LOW_SPEED) != 0);
    return 0;
}

static int uhci_enumerate_device(uint32_t controller_id, uint8_t root_port,
                                 uint8_t parent_address, uint8_t parent_low_speed,
                                 uint8_t parent_max_packet, uint8_t parent_port,
                                 uint8_t hub_depth)
{
    struct uhci_controller *controller = &uhci_controllers[controller_id];
    struct {
        uint8_t interface_number;
        uint8_t protocol;
        uint8_t endpoint;
        uint16_t max_packet, report_size;
        bool boot;
    } pending[USB_UHCI_MAX_HID];
    uint8_t *data = uhci_controllers[controller_id].dma->control_data;
    uint8_t low_speed;
    uint8_t max_packet = 8;
    uint8_t address;
    uint8_t configuration;
    uint16_t total_length;
    uint32_t pending_count = 0;
    int current_hid = -1;
    uint8_t hub_found = 0;
    int port_status;
    uint8_t port = parent_address ? parent_port : root_port;
    if (parent_address) {
        port_status = uhci_hub_reset_port(controller, parent_address,
                                          parent_low_speed, parent_max_packet,
                                          parent_port, &low_speed);
    } else {
        port_status = uhci_reset_port(controller, root_port);
    }
    if (port_status < 0) {
        return port_status;
    }
    if (!parent_address) {
        low_speed = (uint8_t)((uhci_read16(controller,
                                           (uint16_t)(UHCI_REG_PORTSC1 + root_port * 2u)) &
                               UHCI_PORT_LOW_SPEED) != 0);
    }
    usb_memzero(data, USB_UHCI_MAX_CONFIG);
    if (usb_control_in(controller, 0, low_speed, max_packet, USB_REQ_GET_DESCRIPTOR,
                       (uint16_t)(USB_DESC_DEVICE << 8), 0, data, 8) < 0) {
        return -1;
    }
    if (data[0] < 8 || data[1] != USB_DESC_DEVICE) {
        return -1;
    }
    max_packet = data[7];
    if (max_packet != 8 && max_packet != 16 && max_packet != 32 && max_packet != 64) {
        max_packet = 8;
    }
    address = controller->next_address++;
    if (!address || usb_control_no_data(controller, 0, low_speed, max_packet,
                                        0, USB_REQ_SET_ADDRESS, address, 0) < 0) {
        return -1;
    }
    kernel_api->sleep_ms(2);
    if (usb_control_in(controller, address, low_speed, max_packet,
                       USB_REQ_GET_DESCRIPTOR, (uint16_t)(USB_DESC_DEVICE << 8),
                       0, data, 18) < 0) {
        return -1;
    }
    if (usb_control_in(controller, address, low_speed, max_packet,
                       USB_REQ_GET_DESCRIPTOR, (uint16_t)(USB_DESC_CONFIGURATION << 8),
                       0, data, 9) < 0 || data[1] != USB_DESC_CONFIGURATION) {
        return -1;
    }
    total_length = (uint16_t)data[2] | ((uint16_t)data[3] << 8);
    if (total_length < 9 || total_length > USB_UHCI_MAX_CONFIG) {
        return -1;
    }
    if (usb_control_in(controller, address, low_speed, max_packet,
                       USB_REQ_GET_DESCRIPTOR, (uint16_t)(USB_DESC_CONFIGURATION << 8),
                       0, data, total_length) < 0) {
        return -1;
    }
    configuration = data[5];
    for (uint32_t offset = 0; offset + 2u <= total_length;) {
        uint8_t length = data[offset];
        uint8_t type = data[offset + 1u];
        if (length < 2 || offset + length > total_length) {
            break;
        }
        if (type == 4 && length >= 9) {
            uint8_t class_code = data[offset + 5u];
            uint8_t subclass = data[offset + 6u];
            uint8_t protocol = data[offset + 7u];
            current_hid = -1;
            if (class_code == USB_CLASS_HUB && !hub_found) {
                hub_found = 1;
            }
            bool boot = subclass == USB_HID_SUBCLASS_BOOT &&
                (protocol == USB_HID_PROTOCOL_KEYBOARD || protocol == USB_HID_PROTOCOL_MOUSE);
            if (class_code == USB_CLASS_HID && !data[offset + 3u] &&
                (boot || (!subclass && !protocol)) && pending_count < USB_UHCI_MAX_HID) {
                current_hid = (int)pending_count;
                pending[pending_count].interface_number = data[offset + 2u];
                pending[pending_count].protocol = protocol;
                pending[pending_count].endpoint = 0;
                pending[pending_count].max_packet = 0;
                pending[pending_count].report_size = 0;
                pending[pending_count].boot = boot;
                ++pending_count;
            }
        } else if (type == 0x21 && current_hid >= 0) {
            pending[current_hid].report_size = usb_hid_report_size(data + offset, length);
        } else if (type == 5 && length >= 7 && current_hid >= 0) {
            uint8_t endpoint = data[offset + 2u];
            uint8_t attributes = data[offset + 3u];
            if (!pending[current_hid].endpoint && (endpoint & 0x80u) &&
                (attributes & 0x03u) == USB_EP_INTERRUPT) {
                pending[current_hid].endpoint = endpoint & 0x0fu;
                pending[current_hid].max_packet =
                    ((uint16_t)data[offset + 4u] |
                     ((uint16_t)data[offset + 5u] << 8)) & 0x07ffu;
                if (!pending[current_hid].max_packet ||
                    pending[current_hid].max_packet > (low_speed ? 8 : 64))
                    pending[current_hid].endpoint = 0;
            }
        }
        offset += length;
    }
    if (!pending_count && !hub_found) {
        return -1;
    }
    if (usb_control_no_data(controller, address, low_speed, max_packet,
                            0, USB_REQ_SET_CONFIGURATION, configuration, 0) < 0) {
        console_error("[usb] UHCI port=%u set configuration failed\n", port);
        return -1;
    }
    if (hub_found && hub_depth < USB_UHCI_MAX_HUB_DEPTH) {
        uint8_t hub_descriptor[9];
        if (usb_control_in_type(controller, address, low_speed, max_packet,
                                0xa0u, USB_REQ_GET_DESCRIPTOR,
                                (uint16_t)(USB_DESC_HUB << 8), 0,
                                hub_descriptor, sizeof(hub_descriptor)) == 0 &&
            hub_descriptor[1] == USB_DESC_HUB && hub_descriptor[2] != 0) {
            uint8_t hub_ports = hub_descriptor[2];
            if (hub_ports > USB_UHCI_MAX_HUB_PORTS) {
                hub_ports = USB_UHCI_MAX_HUB_PORTS;
            }
            console_info("[usb] UHCI hub address=%u ports=%u depth=%u\n",
                           address, hub_ports, hub_depth);
            for (uint8_t hub_port = 1; hub_port <= hub_ports; ++hub_port) {
                (void)uhci_enumerate_device(controller_id, hub_port, address,
                                             low_speed, max_packet, hub_port,
                                             (uint8_t)(hub_depth + 1u));
            }
        }
    }
    for (uint32_t i = 0; i < pending_count; ++i) {
        struct usb_hid_device *device;
        uint8_t qh_index;
        if (!pending[i].endpoint || controller->qh_count >= USB_UHCI_QH_COUNT) {
            continue;
        }
        struct usb_hid_state input = {0};
        uint16_t report_size = pending[i].report_size;
        if (pending[i].protocol != USB_HID_PROTOCOL_KEYBOARD && report_size &&
            report_size <= USB_HID_MAX_REPORT_DESCRIPTOR) {
            uint8_t setup[8];
            uint32_t actual;
            usb_setup_request(setup, 0x81u, USB_REQ_GET_DESCRIPTOR, 0x2200u,
                              pending[i].interface_number, report_size);
            int result = uhci_control_transfer(controller, address, low_speed, max_packet,
                                               setup, data, report_size, &actual);
            if (!result && actual == report_size)
                usb_hid_mouse_parse(&input, data, actual, pending[i].max_packet);
            else if (result && result != -EPIPE) continue;
        }
        if (!pending[i].boot && !input.mouse_layout_count) continue;
        if (pending[i].boot && usb_control_no_data(controller, address, low_speed, max_packet,
                                0x21u, USB_REQ_SET_PROTOCOL, input.mouse_layout_count != 0,
                                pending[i].interface_number) < 0) {
            console_error("[usb] UHCI port=%u HID interface=%u protocol setup failed\n",
                           port, pending[i].interface_number);
            continue;
        }
        int idle = usb_control_no_data(controller, address, low_speed, max_packet,
                                0x21u, USB_REQ_SET_IDLE, 0, pending[i].interface_number);
        if (idle < 0 && idle != -EPIPE) continue;
        qh_index = controller->qh_count;
        if (uhci_schedule_add(controller_id, qh_index) < 0) {
            console_error("[usb] UHCI port=%u HID interface=%u schedule full\n",
                           port, pending[i].interface_number);
            continue;
        }
        device = &usb_hid_devices[controller_id][qh_index - 2u];
        usb_memzero(device, sizeof(*device));
        device->used = 1;
        device->keyboard = pending[i].protocol == USB_HID_PROTOCOL_KEYBOARD;
        device->mouse = !device->keyboard;
        device->input = input;
        device->controller = (uint8_t)controller_id;
        device->address = address;
        device->low_speed = low_speed;
        device->interface_number = pending[i].interface_number;
        device->endpoint = pending[i].endpoint;
        device->max_packet = pending[i].max_packet;
        device->qh_index = qh_index;
        device->td_index = (uint8_t)(qh_index - 2u);
        if (device->mouse) {
            uint32_t width=0,height=0;
            if(!kernel_api->framebuffer_size(&width,&height)) {
                device->input.x=(int32_t)(width/2u);device->input.y=(int32_t)(height/2u);
            }
        }
        console_info("[usb] UHCI HID %s address=%u port=%u endpoint=%u packet=%u speed=%s\n",
                       device->keyboard ? "keyboard" : "mouse", address, port,
                       device->endpoint, device->max_packet,
                       low_speed ? "low" : "full");
    }
    return 0;
}

static void uhci_arm_hid(struct usb_hid_device *device)
{
    struct uhci_td *td;
    struct uhci_qh *qh;
    if (!device || !device->used) {
        return;
    }
    td = &uhci_controllers[device->controller].dma->hid_tds[device->td_index];
    qh = &uhci_controllers[device->controller].dma->qhs[device->qh_index];
    usb_memzero(td, sizeof(*td));
    td->link = UHCI_LINK_TERMINATE;
    td->status = UHCI_TD_ACTIVE | UHCI_TD_ERROR_COUNT | UHCI_TD_INTERRUPT |
                 (device->low_speed ? UHCI_TD_LOW_SPEED : 0);
    td->token = uhci_token(UHCI_PID_IN, device->address, device->endpoint,
                           device->data_toggle, device->max_packet);
    td->buffer = usb_phys(uhci_controllers[device->controller].dma->hid_reports[device->td_index]);
    qh->element = usb_phys(td);
    __asm__ volatile("mfence" ::: "memory");
}

static void uhci_poll_controller(uint32_t controller_id)
{
    for (uint32_t i = 0; i < USB_UHCI_MAX_HID; ++i) {
        struct usb_hid_device *device = &usb_hid_devices[controller_id][i];
        struct uhci_td *td;
        uint32_t status;
        uint32_t actual;
        if (!device->used) {
            continue;
        }
        td = &uhci_controllers[controller_id].dma->hid_tds[i];
        status = td->status;
        if (status & UHCI_TD_ACTIVE) {
            continue;
        }
        actual = status & 0x7ffu;
        actual = actual == 0x7ffu ? 0 : actual + 1u;
        if (!(status & UHCI_TD_FATAL) && actual) {
            if (actual > device->max_packet) {
                actual = device->max_packet;
            }
            if (device->keyboard) {
                usb_hid_keyboard_report(device, uhci_controllers[controller_id].dma->hid_reports[i], actual);
            } else if (device->mouse) {
                usb_hid_mouse_report(device, uhci_controllers[controller_id].dma->hid_reports[i], actual);
            }
            device->data_toggle ^= 1u;
        }
        uhci_arm_hid(device);
    }
}

/** @brief Disable bus mastering and prove a controller halted before DMA release.
 * @param controller Retained controller with no admitted input poll callbacks.
 * @return Zero, -EIO for PCI readback failure, or -ETIMEDOUT retaining all DMA.
 * Task teardown outside execution/IRQ locks; bounded sleeps require no device IRQ.
 */
static int uhci_quiesce_controller(struct uhci_controller *controller)
{
    if(!controller->io_base) return 0;
    uint16_t command=kernel_api->pci_read16(controller->bus,controller->slot,
                                           controller->function,0x04);
    kernel_api->pci_write16(controller->bus,controller->slot,controller->function,
                            0x04,command&(uint16_t)~4u);
    if(kernel_api->pci_read16(controller->bus,controller->slot,controller->function,0x04)&4u)
        return -EIO;
    uhci_write16(controller,UHCI_REG_INTR,0);
    uhci_write16(controller,UHCI_REG_CMD,0);
    for(unsigned attempt=0;attempt<100;++attempt) {
        if(uhci_read16(controller,UHCI_REG_STATUS)&UHCI_STATUS_HALTED) return 0;
        kernel_api->sleep_ms(1);
    }
    return -ETIMEDOUT;
}

/** @brief Drain poll sources and all hardware before releasing any owned schedule.
 * Task teardown via the driver owner ledger. Failed admission/HALT proof reports
 * an error and preserves the full DMA/controller state for a later retry.
 */
static void uhci_driver_fini(void)
{
    if(!kernel_api) return;
    for(unsigned i=0;i<USB_UHCI_MAX_CONTROLLERS;++i) {
        struct uhci_controller *controller=&uhci_controllers[i];
        if(controller->host) {
            int error=usb_host_unregister(controller->host);
            if(error) {kernel_api->report_teardown_failure(error);return;}
            controller->host=NULL;
        }
    }
    for(unsigned i=0;i<USB_UHCI_MAX_CONTROLLERS;++i) {
        int error=uhci_quiesce_controller(&uhci_controllers[i]);
        if(error) {kernel_api->report_teardown_failure(error);return;}
    }
    for(unsigned i=0;i<USB_UHCI_MAX_CONTROLLERS;++i) {
        for(unsigned n=0;n<USB_UHCI_MAX_HID;++n) {
            struct usb_hid_device *device=&usb_hid_devices[i][n];
            if(device->used) usb_hid_boot_release(&device->input);
        }
        if(uhci_controllers[i].dma_phys)
            kernel_api->free_dma(uhci_controllers[i].dma_phys,
                                 (sizeof(struct uhci_dma)+4095u)/4096u);
    }
    usb_memzero(uhci_controllers,sizeof(uhci_controllers));
    usb_memzero(usb_hid_devices,sizeof(usb_hid_devices));
}

/** @brief Poll one stable controller after the permanent USB core pins its LIVE owner.
 * @param opaque Retained controller metadata from its exclusively owned registration.
 * IRQ context; bounded HID work, no allocation or wait.
 */
static void uhci_host_poll(void *opaque)
{
    struct uhci_controller *controller=opaque;
    if(!controller->ready || !controller->dma)return;
    for(unsigned port=0;port<controller->port_count;++port)
        if(uhci_read16(controller,UHCI_REG_PORTSC1+port*2u)&UHCI_PORT_CONNECT_CHANGE)
            controller->port_work=1;
    if(controller->port_work) {
        usb_host_request_service(controller->host);return;
    }
    uhci_poll_controller((uint32_t)(controller-uhci_controllers));
}

/** @brief Re-enumerate a changed companion controller outside IRQ context.
 * @param opaque Retained controller under non-overlapping USB service admission.
 * No global execution lock spans reset/debounce. Hardware is halted before its
 * old descriptors are rewritten; held input is released before republishing.
 */
static void uhci_host_service(void *opaque)
{
    struct uhci_controller *controller=opaque;
    if(!controller->port_work || !controller->dma)return;
    controller->port_work=0;controller->ready=0;
    uhci_write16(controller,UHCI_REG_CMD,0);
    for(unsigned waited=0;!(uhci_read16(controller,UHCI_REG_STATUS)&UHCI_STATUS_HALTED);++waited) {
        if(waited==100) { controller->control_failed=1;return; }
        kernel_api->sleep_ms(1);
    }
    unsigned id=(unsigned)(controller-uhci_controllers);
    for(unsigned i=0;i<USB_UHCI_MAX_HID;++i)
        if(usb_hid_devices[id][i].used)usb_hid_boot_release(&usb_hid_devices[id][i].input);
    usb_memzero(usb_hid_devices[id],sizeof(usb_hid_devices[id]));
    controller->next_address=1;controller->control_failed=0;
    if(uhci_reset_controller(controller)) { controller->control_failed=1;return; }
    for(uint8_t port=0;port<controller->port_count;++port) {
        uint16_t offset=UHCI_REG_PORTSC1+port*2u;
        uint16_t status=uhci_read16(controller,offset);
        uhci_write16(controller,offset,status|UHCI_PORT_CONNECT_CHANGE|UHCI_PORT_ENABLE_CHANGE);
        (void)uhci_enumerate_device(id,port,0,0,8,0,0);
        if(controller->control_failed)return;
    }
    controller->ready=1;
}

/** @brief Probe cached PCI identities and publish only fully prepared UHCI poll sources.
 * @param api Borrowed native service table retained through safe hardware fini.
 * @return Zero, -ENODEV with no controller, or negative init error whose partial
 * hardware/DMA is retained for the owner ledger's fini. No callbacks or DMA use
 * module-static buffers. Task initialization outside the module-table lock.
 */
static int uhci_driver_init(const struct reliefos_driver_kernel_api *api)
{
    if(!api || api->abi_version!=RELIEFOS_DRIVER_ABI_VERSION ||
       api->struct_size<RELIEFOS_DRIVER_PHYS_MAP_API_SIZE || !api->alloc_dma ||
       !api->free_dma || !api->phys_to_virt || !api->pci_enumerate ||
       !api->pci_read16 || !api->pci_read32 || !api->pci_write16 ||
       !api->sleep_ms || !api->framebuffer_size || !api->input_push_mouse ||
       !api->input_push_mouse_wheel || !api->report_teardown_failure) return -EINVAL;
    kernel_api=api;
    uint32_t found=0;
    usb_memzero(uhci_controllers,sizeof(uhci_controllers));
    usb_memzero(usb_hid_devices,sizeof(usb_hid_devices));
    for(uint32_t index=0;;++index) {
        struct reliefos_driver_pci_device pci;
        int error=api->pci_enumerate(index,&pci);
        if(error==-ENODEV) break;
        if(error) return error;
        if(pci.class_code!=UHCI_PCI_CLASS || pci.subclass!=UHCI_PCI_SUBCLASS ||
           pci.prog_if!=UHCI_PCI_PROGIF) continue;
        if(found==USB_UHCI_MAX_CONTROLLERS) return -ENOSPC;
        uint32_t raw_bar=api->pci_read32(pci.bus,pci.slot,pci.function,0x20);
        uint32_t bar=raw_bar&~3u;
        if(!(raw_bar&1u) || !bar || bar>0xffe0u) return -ENODEV;
        struct uhci_controller *controller=&uhci_controllers[found++];
        controller->io_base=(uint16_t)bar;controller->bus=pci.bus;
        controller->slot=pci.slot;controller->function=pci.function;
        controller->port_count=USB_UHCI_MAX_PORTS;controller->next_address=1;
        /* Retire any firmware/previous schedule before preparing new DMA.
         * In particular, a failed PCI master-disable must allocate nothing. */
        error=uhci_quiesce_controller(controller);
        if(error) return error;
        error=uhci_alloc_dma(controller);
        if(error) return error;
        uint16_t command=api->pci_read16(pci.bus,pci.slot,pci.function,0x04);
        api->pci_write16(pci.bus,pci.slot,pci.function,0x04,command|0x0005u);
        error=uhci_reset_controller(controller);
        if(error) return error;
        for(uint8_t port=0;port<controller->port_count;++port) {
            (void)uhci_enumerate_device(found-1u,port,0,0,8,0,0);
            if(controller->control_failed) return -ETIMEDOUT;
            uint16_t offset=UHCI_REG_PORTSC1+port*2u;
            uint16_t status=uhci_read16(controller,offset);
            uhci_write16(controller,offset,status|UHCI_PORT_CONNECT_CHANGE|UHCI_PORT_ENABLE_CHANGE);
        }
        controller->ready=1;
        error=usb_host_register_service(uhci_host_poll,uhci_host_service,controller,THIS_MODULE,&controller->host);
        if(error) return error;
    }
    if(!found) return -ENODEV;
    console_info("[usb] UHCI controllers=%u HID polling enabled\n",found);
    return 0;
}

const struct reliefos_driver_module uhci_driver_module={
    .magic=RELIEFOS_DRIVER_MODULE_MAGIC,.abi_version=RELIEFOS_DRIVER_ABI_VERSION,
    .struct_size=sizeof(struct reliefos_driver_module),.kind=RELIEFOS_DRIVER_KIND_INPUT,
    .name="uhci",.version=1,.init=uhci_driver_init,.fini=uhci_driver_fini,
};

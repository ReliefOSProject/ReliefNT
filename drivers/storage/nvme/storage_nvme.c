#include <reliefnt/console.h>
/*
 * Serialized NVMe 1.x PCI transport with interrupt-driven read continuations.
 *
 * The storage facade submits one request at a time, so this driver deliberately
 * uses one admin queue and one I/O queue per controller.  The queue protocol is
 * still the real NVMe protocol: queue entries are phase checked, data is
 * described with PRPs, and a controller reset rebuilds the queues after a
 * fatal status or timeout. Reads may unwind and retry through the storage
 * owner; writes, flushes and boot/reclaim contexts remain synchronous.
 */

#include "storage_nvme.h"
#include "../../../block/core/storage_core_api.h"
#include <reliefnt/module.h>
#include <reliefnt/heap.h>
#include <reliefnt/mm.h>
#include <reliefnt/pci.h>
#include <reliefnt/paging.h>
#include <reliefnt/sched.h>
#include <reliefnt/time.h>
#include <reliefnt/storage_wait.h>

#define NVME_MAX_CONTROLLERS 8u
#define NVME_MMIO_BYTES 0x4000u
#define NVME_QUEUE_DEPTH 32u
#define NVME_MAX_PRP_ENTRIES (NVME_IO_BUFFER_PAGES - 1u)
#define NVME_WAIT_SPINS 40000000u
#define NVME_MAX_NAMESPACE_SCAN_PAGES 8u

#define NVME_REG_CAP 0x0000u
#define NVME_REG_VS 0x0008u
#define NVME_REG_CC 0x0014u
#define NVME_REG_CSTS 0x001cu
#define NVME_REG_AQA 0x0024u
#define NVME_REG_ASQ 0x0028u
#define NVME_REG_ACQ 0x0030u
#define NVME_REG_DOORBELL 0x1000u

#define NVME_CC_EN 0x00000001u
#define NVME_CC_IOSQES_SHIFT 16u
#define NVME_CC_IOCQES_SHIFT 20u
#define NVME_CSTS_RDY 0x00000001u
#define NVME_CSTS_CFS 0x00000002u

#define NVME_ADMIN_CREATE_IO_SQ 0x01u
#define NVME_ADMIN_CREATE_IO_CQ 0x05u
#define NVME_ADMIN_IDENTIFY 0x06u
#define NVME_IO_WRITE 0x01u
#define NVME_IO_READ 0x02u
#define NVME_IO_FLUSH 0x00u

#define NVME_IDENTIFY_NAMESPACE 0u
#define NVME_IDENTIFY_CONTROLLER 1u
#define NVME_IDENTIFY_ACTIVE_NAMESPACE_LIST 2u



static struct nvme_controller g_nvme_controllers[NVME_MAX_CONTROLLERS];

static void nvme_write32(const struct nvme_controller *controller, uint32_t offset,
                         uint32_t value);
static int nvme_wait_ready(const struct nvme_controller *controller, uint8_t wanted);
/** @brief Free only controller backing for which STOP proved no further DMA.
 * @param controller Stable exclusively locked driver-owned controller.
 * @return Zero, -EINVAL for NULL, -EBUSY when hardware ownership remains.
 */
static int nvme_release_controller_memory(struct nvme_controller *controller);
/** @brief Disable and wait for RDY=0, including a previous incomplete disable.
 * @param controller Stable mapped controller under driver exclusion.
 * @return Zero, -EINVAL or -EIO; failed STOP retains dma_active and all pages.
 */
static int nvme_disable_controller(struct nvme_controller *controller);


static void nvme_cpu_relax(void)
{
    __asm__ volatile("pause");
}

static void nvme_memory_barrier(void)
{
    __asm__ volatile("mfence" ::: "memory");
}

static uint32_t nvme_read32(const struct nvme_controller *controller, uint32_t offset)
{
    return *(volatile uint32_t *)(void *)(controller->mmio + offset);
}

static uint64_t nvme_read64(const struct nvme_controller *controller, uint32_t offset)
{
    return *(volatile uint64_t *)(void *)(controller->mmio + offset);
}

static void nvme_write32(const struct nvme_controller *controller, uint32_t offset,
                         uint32_t value)
{
    *(volatile uint32_t *)(void *)(controller->mmio + offset) = value;
}

static void nvme_write64(const struct nvme_controller *controller, uint32_t offset,
                         uint64_t value)
{
    *(volatile uint64_t *)(void *)(controller->mmio + offset) = value;
}

static int nvme_wait_ready(const struct nvme_controller *controller, uint8_t wanted)
{
    for (uint32_t i = 0; i < NVME_WAIT_SPINS; ++i) {
        uint32_t status = nvme_read32(controller, NVME_REG_CSTS);
        if ((status & NVME_CSTS_CFS) != 0) {
            return -5;
        }
        if (((status & NVME_CSTS_RDY) != 0) == (wanted != 0)) {
            return 0;
        }
        nvme_cpu_relax();
    }
    return -5;
}

/** @brief Reset queue RAM and software identities only after proven controller STOP.
 * @param controller Task-owned stopped controller; IRQ CQ access is excluded.
 */
static void nvme_reset_queue_state(struct nvme_controller *controller)
{
    if (!controller) {
        return;
    }
    uint64_t flags;kernel_spin_lock_irqsave(&controller->completion_lock,&flags);
    if (controller->admin_sq) {
        storage_memzero(controller->admin_sq,
                        (size_t)controller->queue_depth * sizeof(*controller->admin_sq));
    }
    if (controller->admin_cq) {
        storage_memzero(controller->admin_cq,
                        (size_t)controller->queue_depth * sizeof(*controller->admin_cq));
    }
    if (controller->io_sq) {
        storage_memzero(controller->io_sq,
                        (size_t)controller->queue_depth * sizeof(*controller->io_sq));
    }
    if (controller->io_cq) {
        storage_memzero(controller->io_cq,
                        (size_t)controller->queue_depth * sizeof(*controller->io_cq));
    }
    controller->admin_sq_tail = 0;
    controller->admin_cq_head = 0;
    controller->io_sq_tail = 0;
    controller->io_cq_head = 0;
    controller->cq_phase_admin = 1;
    controller->cq_phase_io = 1;
    controller->next_command_id = 0;
    controller->completion_active=false;controller->completion_done=false;
    controller->queue_fault=false;controller->pending_read.active=false;
    controller->queues_live=true;
    kernel_spin_unlock_irqrestore(&controller->completion_lock,flags);
}

/** @brief Disable hardware and await RDY=0 even when CC.EN is already clear.
 * @param controller Exclusively locked mapped controller with owned DMA pages.
 * @return Zero only after RDY clears, -EINVAL or -EIO. Sticky CFS does not
 * prevent observing a stopped device; failed STOP retains backing ownership.
 */
static int nvme_disable_controller(struct nvme_controller *controller)
{
    if (!controller || !controller->mmio) return -22;
    uint64_t flags;kernel_spin_lock_irqsave(&controller->completion_lock,&flags);
    controller->queues_live=false;
    kernel_spin_unlock_irqrestore(&controller->completion_lock,flags);
    uint32_t cc = nvme_read32(controller, NVME_REG_CC);
    controller->ready = 0;
    if (nvme_read32(controller, NVME_REG_CSTS) & NVME_CSTS_RDY)
        controller->dma_active = 1;
    nvme_write32(controller, NVME_REG_CC, cc & ~NVME_CC_EN);
    nvme_memory_barrier();
    for (uint32_t i = 0; i < NVME_WAIT_SPINS; ++i) {
        if (!(nvme_read32(controller, NVME_REG_CSTS) & NVME_CSTS_RDY)) {
            nvme_memory_barrier();
            controller->dma_active = 0;
            return 0;
        }
        nvme_cpu_relax();
    }
    return -5;
}

static uint32_t nvme_doorbell_offset(const struct nvme_controller *controller,
                                     uint16_t queue_id, uint8_t completion)
{
    return NVME_REG_DOORBELL +
           ((uint32_t)queue_id * 2u + (completion ? 1u : 0u)) *
               controller->doorbell_stride;
}

static int nvme_allocate_pages(uint32_t pages, uint64_t *out_phys,
                               uint8_t **out_virtual);

static int nvme_allocate_page(uint64_t *out_phys, uint8_t **out_virtual)
{
    return nvme_allocate_pages(1u, out_phys, out_virtual);
}

static int nvme_allocate_pages(uint32_t pages, uint64_t *out_phys,
                               uint8_t **out_virtual)
{
    uint64_t phys;
    void *mapping;
    uint64_t bytes;
    if (!pages || !out_phys || !out_virtual) {
        return -22;
    }
    bytes = (uint64_t)pages * NVME_PAGE_SIZE;
    phys = mm_alloc_pages(pages);
    if (!phys || (phys & (NVME_PAGE_SIZE - 1u)) != 0 ||
        !paging_kernel_direct_map_range(phys, bytes)) {
        if (phys) {
            mm_free_pages(phys, pages);
        }
        return -12;
    }
    mapping = paging_kernel_direct_map(phys);
    if (!mapping) {
        mm_free_pages(phys, pages);
        return -12;
    }
    storage_memzero(mapping, (size_t)bytes);
    *out_phys = phys;
    *out_virtual = (uint8_t *)mapping;
    return 0;
}

static void nvme_release_pages(uint64_t *phys, uint32_t pages)
{
    if (phys && *phys) {
        mm_free_pages(*phys, pages ? pages : 1u);
    }
    if (phys) {
        *phys = 0;
    }
}

static void nvme_release_page(uint64_t *phys)
{
    nvme_release_pages(phys, 1u);
}

/** @brief Reclaim pages only after the hardware DMA ownership bit was retired.
 * @param controller Stable exclusively owned controller, retained on error.
 * @return Zero, -EINVAL for NULL, or -EBUSY while DMA may still run. No I/O.
 */
static int nvme_release_controller_memory(struct nvme_controller *controller)
{
    if (!controller) return -22;
    if (controller->dma_active) return -16;
    nvme_release_page(&controller->admin_sq_phys);
    nvme_release_page(&controller->admin_cq_phys);
    nvme_release_page(&controller->io_sq_phys);
    nvme_release_page(&controller->io_cq_phys);
    nvme_release_page(&controller->identify_phys);
    nvme_release_page(&controller->namespace_list_phys);
    nvme_release_pages(&controller->io_buffer_phys,
                       controller->io_buffer_pages ? controller->io_buffer_pages : 1u);
    nvme_release_page(&controller->prp_list_phys);
    controller->admin_sq = 0;
    controller->admin_cq = 0;
    controller->io_sq = 0;
    controller->io_cq = 0;
    controller->identify_buffer = 0;
    controller->namespace_list = 0;
    controller->io_buffer = 0;
    controller->prp_list = 0;
    controller->io_buffer_pages = 0;
    return 0;
}

/** @brief Complete an admin or non-replayable I/O command by bounded polling.
 * @param controller Task-locked controller. @param admin Select admin queue.
 * @param command Prepared command copied to owned queue RAM.
 * @return Zero or native errno. I/O uses the same completion state as the ISR.
 */
static int nvme_submit_locked(struct nvme_controller *controller, uint8_t admin,
                              struct nvme_command *command)
{
    struct nvme_command *sq;
    struct nvme_completion *cq;
    uint16_t *sq_tail;
    uint16_t *cq_head;
    uint8_t *cq_phase;
    uint16_t queue_id;
    uint16_t command_id;
    uint16_t status;

    if (!controller || !controller->ready || !command || !controller->queue_depth) {
        return -22;
    }
    if(!admin) {
        int rc=nvme_queue_issue(controller,command);
        if(rc)return rc;
        for(uint32_t i=0;i<NVME_WAIT_SPINS;++i) {
            rc=nvme_queue_poll(controller);
            if(rc!=-11)return rc;
            nvme_cpu_relax();
        }
        return -5;
    }
    sq = controller->admin_sq;
    cq = controller->admin_cq;
    sq_tail = &controller->admin_sq_tail;
    cq_head = &controller->admin_cq_head;
    cq_phase = &controller->cq_phase_admin;
    queue_id = 0;
    if (!sq || !cq) {
        return -22;
    }

    command_id = ++controller->next_command_id;
    if (command_id == 0) {
        command_id = ++controller->next_command_id;
    }
    command->cdw0 = (command->cdw0 & 0xffu) | ((uint32_t)command_id << 16);
    sq[*sq_tail] = *command;
    nvme_memory_barrier();
    *sq_tail = (uint16_t)((*sq_tail + 1u) % controller->queue_depth);
    nvme_write32(controller, nvme_doorbell_offset(controller, queue_id, 0), *sq_tail);

    for (uint32_t i = 0; i < NVME_WAIT_SPINS; ++i) {
        nvme_memory_barrier();
        status = cq[*cq_head].status;
        if ((status & 1u) == *cq_phase) {
            if (cq[*cq_head].command_id != command_id) {
                console_warn("[reliefnt] nvme unexpected completion cid=%u expected=%u qid=%u\n",
                               cq[*cq_head].command_id, command_id, queue_id);
                return -5;
            }
            nvme_memory_barrier();
            *cq_head = (uint16_t)((*cq_head + 1u) % controller->queue_depth);
            if (*cq_head == 0) {
                *cq_phase ^= 1u;
            }
            nvme_write32(controller, nvme_doorbell_offset(controller, queue_id, 1), *cq_head);
            /* Status bits 15:1 are the phase-cleared SCT/SC value. */
            if ((status & 0xfffeu) != 0) {
                console_error("[reliefnt] nvme completion error pci=%u:%u.%u qid=%u cid=%u status=0x%x\n",
                               controller->bus, controller->slot, controller->function,
                               queue_id, command_id, status);
                return -5;
            }
            return 0;
        }
        if ((nvme_read32(controller, NVME_REG_CSTS) & NVME_CSTS_CFS) != 0) {
            return -5;
        }
        nvme_cpu_relax();
    }
    console_error("[reliefnt] nvme timeout pci=%u:%u.%u qid=%u opcode=0x%x\n",
                   controller->bus, controller->slot, controller->function,
                   queue_id, command->cdw0 & 0xffu);
    return -5;
}

static int nvme_submit(struct nvme_controller *controller, uint8_t admin,
                       struct nvme_command *command)
{
    int ret;
    if (!controller) {
        return -22;
    }
    kernel_spin_lock(&controller->lock);
    ret = nvme_submit_locked(controller, admin, command);
    kernel_spin_unlock(&controller->lock);
    return ret;
}

static int nvme_identify(struct nvme_controller *controller, uint32_t nsid,
                         uint8_t cns, uint8_t *buffer, uint64_t buffer_phys)
{
    struct nvme_command command;
    if (!controller || !buffer || !buffer_phys) {
        return -22;
    }
    storage_memzero(buffer, NVME_PAGE_SIZE);
    storage_memzero(&command, sizeof(command));
    command.cdw0 = NVME_ADMIN_IDENTIFY;
    command.nsid = nsid;
    command.prp1 = buffer_phys;
    command.cdw10 = cns;
    return nvme_submit(controller, 1, &command);
}

static void nvme_copy_model(char out[41], const uint8_t *model)
{
    uint32_t end = 40;
    if (!out) {
        return;
    }
    while (end && (model[end - 1u] == ' ' || model[end - 1u] == 0)) {
        --end;
    }
    for (uint32_t i = 0; i < end; ++i) {
        uint8_t c = model[i];
        out[i] = (c >= 0x20u && c < 0x7fu) ? (char)c : '?';
    }
    out[end] = 0;
}

/** @brief Create one physical I/O CQ/SQ, enabling IV zero only with an owned IRQ.
 * @param controller Ready admin queue under task/controller exclusion.
 * @return Zero or bounded admin command error; no DMA backing is released here.
 */
static int nvme_create_io_queues_locked(struct nvme_controller *controller)
{
    struct nvme_command command;
    uint32_t queue_size;
    int ret;
    if (!controller) {
        return -22;
    }
    queue_size = (uint32_t)(controller->queue_depth - 1u) << 16;

    storage_memzero(&command, sizeof(command));
    command.cdw0 = NVME_ADMIN_CREATE_IO_CQ;
    command.prp1 = controller->io_cq_phys;
    command.cdw10 = 1u | queue_size;
    /* PC=1, IEN only with an owned vector, IV=0 for MSI/MSI-X entry zero. */
    command.cdw11 = 1u | (controller->irq_handle ? 2u : 0u);
    ret = nvme_submit_locked(controller, 1, &command);
    if (ret < 0) {
        return ret;
    }

    storage_memzero(&command, sizeof(command));
    command.cdw0 = NVME_ADMIN_CREATE_IO_SQ;
    command.prp1 = controller->io_sq_phys;
    command.cdw10 = 1u | queue_size;
    command.cdw11 = 1u | (1u << 16); /* contiguous, attached to CQ 1 */
    return nvme_submit_locked(controller, 1, &command);
}

static int nvme_create_io_queues(struct nvme_controller *controller)
{
    int ret;
    kernel_spin_lock(&controller->lock);
    ret = nvme_create_io_queues_locked(controller);
    kernel_spin_unlock(&controller->lock);
    return ret;
}

/** @brief Publish owned queues and enable hardware only after proven STOP.
 * @param controller Stable mapped driver-owned controller, task context.
 * @return Zero or native error; once enabled dma_active retains all backing
 * until a later successful STOP, including initialization timeout/error.
 */
static int nvme_program_controller(struct nvme_controller *controller)
{
    uint32_t cc;
    int ret;
    if (!controller || !controller->mmio) {
        return -22;
    }
    ret = nvme_disable_controller(controller);
    if (ret < 0) {
        return ret;
    }
    nvme_reset_queue_state(controller);
    nvme_write32(controller, NVME_REG_AQA,
                 (uint32_t)(controller->queue_depth - 1u) |
                 ((uint32_t)(controller->queue_depth - 1u) << 16));
    nvme_write64(controller, NVME_REG_ASQ, controller->admin_sq_phys);
    nvme_write64(controller, NVME_REG_ACQ, controller->admin_cq_phys);
    nvme_memory_barrier();
    cc = NVME_CC_EN | (6u << NVME_CC_IOSQES_SHIFT) |
         (4u << NVME_CC_IOCQES_SHIFT);
    /* Enable bus mastering only after STOP and complete owned queue setup. */
    uint16_t pci_command = pci_config_read16(controller->bus, controller->slot,
                                            controller->function, 0x04);
    pci_config_write16(controller->bus, controller->slot, controller->function,
                       0x04, (uint16_t)(pci_command | 0x0006u));
    controller->dma_active = 1;
    nvme_write32(controller, NVME_REG_CC, cc);
    ret = nvme_wait_ready(controller, 1);
    if (ret < 0) {
        return ret;
    }
    controller->ready = 1;
    if(controller->irq_mode==2)nvme_write32(controller,0x10u,1u); /* INTMC, MSI only. */
    return nvme_create_io_queues(controller);
}

/** @brief Rebuild queue state only after the failed controller stopped DMA.
 * @param controller Stable controller with its lock held by the I/O caller.
 * @return Zero or native error; failed STOP preserves old queue/data pages and
 * marks the controller unavailable without clearing hardware ownership.
 */
static int nvme_reinitialize_controller(struct nvme_controller *controller)
{
    int ret;
    if (!controller || !controller->mmio) {
        return -22;
    }
    console_info("[reliefnt] NVMe resetting controller pci=%u:%u.%u\n",
                   controller->bus, controller->slot, controller->function);
    ret = nvme_disable_controller(controller);
    if (ret == 0) {
        nvme_reset_queue_state(controller);
        nvme_write32(controller, NVME_REG_AQA,
                     (uint32_t)(controller->queue_depth - 1u) |
                     ((uint32_t)(controller->queue_depth - 1u) << 16));
        nvme_write64(controller, NVME_REG_ASQ, controller->admin_sq_phys);
        nvme_write64(controller, NVME_REG_ACQ, controller->admin_cq_phys);
        nvme_memory_barrier();
        controller->dma_active = 1;
        nvme_write32(controller, NVME_REG_CC,
                     NVME_CC_EN | (6u << NVME_CC_IOSQES_SHIFT) |
                     (4u << NVME_CC_IOCQES_SHIFT));
        ret = nvme_wait_ready(controller, 1);
        if (ret == 0) {
            controller->ready = 1;
            if(controller->irq_mode==2)nvme_write32(controller,0x10u,1u);
            ret = nvme_create_io_queues_locked(controller);
        }
    }
    if (ret < 0) {
        controller->ready = 0;
        console_error("[reliefnt] NVMe controller reset failed pci=%u:%u.%u ret=%d\n",
                       controller->bus, controller->slot, controller->function, ret);
    }
    return ret;
}

/** @brief Bound transfers by Identify Controller MDTS and owned DMA capacity.
 * @param mdts Controller's MDTS byte; zero advertises no protocol limit.
 * @return Maximum bytes, at most NVME_MAX_IO_BYTES. Initialization
 * already rejects CAP.MPSMIN != 0, so MDTS units are exactly 4096 bytes.
 * Large exponents saturate before shifting and cannot overflow the bound.
 */
static uint32_t nvme_transfer_limit(uint8_t mdts)
{
    if (!mdts || mdts >= 32u) return NVME_MAX_IO_BYTES;
    uint64_t bytes = (uint64_t)NVME_PAGE_SIZE << mdts;
    return bytes < NVME_MAX_IO_BYTES ? (uint32_t)bytes : NVME_MAX_IO_BYTES;
}

/** @brief Validate native NVMe capabilities and create owned queues/data pages.
 * @param controller Reserved mapped slot, BSP probe or serialized task context.
 * @return Zero or native error; partial allocations are freed only after STOP.
 * Failed STOP retains the occupied slot and pages for cleanup/retry.
 */
static int nvme_initialize_controller(struct nvme_controller *controller)
{
    uint64_t cap;
    uint32_t max_entries;
    uint32_t mpsmin;
    uint32_t mpsmax;
    uint32_t version;
    int ret;

    if (!controller || !controller->mmio) {
        return -22;
    }
    cap = nvme_read64(controller, NVME_REG_CAP);
    if ((cap & (1ULL << 37)) == 0) {
        console_error("[reliefnt] nvme pci=%u:%u.%u does not expose the NVM command set\n",
                       controller->bus, controller->slot, controller->function);
        return -95;
    }
    version = nvme_read32(controller, NVME_REG_VS);
    if ((version >> 16) == 0 || (version >> 16) > 2u) {
        console_warn("[reliefnt] nvme pci=%u:%u.%u unsupported version %u.%u\n",
                       controller->bus, controller->slot, controller->function,
                       version >> 16, (version >> 8) & 0xffu);
        return -95;
    }
    mpsmin = (uint32_t)((cap >> 48) & 0x0fu);
    mpsmax = (uint32_t)((cap >> 52) & 0x0fu);
    if (mpsmin != 0 || mpsmax < mpsmin) {
        console_warn("[reliefnt] nvme pci=%u:%u.%u requires unsupported page size mps=%u..%u\n",
                       controller->bus, controller->slot, controller->function, mpsmin, mpsmax);
        return -95;
    }
    max_entries = (uint32_t)(cap & 0xffffu) + 1u;
    if (max_entries < 2u) {
        return -95;
    }
    controller->queue_depth = (uint16_t)min_u32(max_entries, NVME_QUEUE_DEPTH);
    /* Queue memory is one 4 KiB physically contiguous page.  A 32-entry
     * queue exactly fits both 64-byte SQEs and 16-byte CQEs. */
    if (controller->queue_depth > 32u) {
        controller->queue_depth = 32u;
    }
    controller->cap = cap;
    controller->doorbell_stride = 4u << ((cap >> 32) & 0x0fu);
    if (controller->doorbell_stride == 0 || controller->doorbell_stride > 1024u) {
        return -95;
    }

    ret = nvme_disable_controller(controller);
    if (ret < 0) return ret;

    ret = nvme_allocate_page(&controller->admin_sq_phys, (uint8_t **)(void *)&controller->admin_sq);
    if (ret < 0) goto fail;
    ret = nvme_allocate_page(&controller->admin_cq_phys, (uint8_t **)(void *)&controller->admin_cq);
    if (ret < 0) goto fail;
    ret = nvme_allocate_page(&controller->io_sq_phys, (uint8_t **)(void *)&controller->io_sq);
    if (ret < 0) goto fail;
    ret = nvme_allocate_page(&controller->io_cq_phys, (uint8_t **)(void *)&controller->io_cq);
    if (ret < 0) goto fail;
    ret = nvme_allocate_page(&controller->identify_phys, &controller->identify_buffer);
    if (ret < 0) goto fail;
    ret = nvme_allocate_page(&controller->namespace_list_phys, &controller->namespace_list);
    if (ret < 0) goto fail;
    ret = nvme_allocate_pages(NVME_IO_BUFFER_PAGES, &controller->io_buffer_phys,
                              &controller->io_buffer);
    if (ret < 0) goto fail;
    controller->io_buffer_pages = NVME_IO_BUFFER_PAGES;
    ret = nvme_allocate_page(&controller->prp_list_phys,
                             (uint8_t **)(void *)&controller->prp_list);
    if (ret < 0) goto fail;
    nvme_interrupt_prepare(controller);

    ret = nvme_program_controller(controller);
    if (ret < 0) goto fail;
    ret = nvme_identify(controller, 0, NVME_IDENTIFY_CONTROLLER,
                        controller->identify_buffer, controller->identify_phys);
    if (ret < 0) goto fail;
    controller->max_bytes = nvme_transfer_limit(controller->identify_buffer[77u]);
    controller->namespace_count = storage_get_u32(controller->identify_buffer + 516u);
    nvme_copy_model(controller->model, controller->identify_buffer + 24u);
    if (!controller->model[0]) {
        storage_copy_text(controller->model, sizeof(controller->model), "NVMe Controller");
    }
    console_info("[reliefnt] NVMe controller ready pci=%u:%u.%u model=\"%s\" namespaces=%u qdepth=%u max_bytes=%u irq=%s\n",
                   controller->bus, controller->slot, controller->function,
                   controller->model, controller->namespace_count, controller->queue_depth,
                   controller->max_bytes,
                   controller->irq_mode==1 ? "msix" : controller->irq_mode==2 ? "msi" : "poll");
    return 0;

fail:
    nvme_interrupt_stop(controller);
    controller->ready = 0;
    if (!nvme_disable_controller(controller)) {
        (void)nvme_release_controller_memory(controller);
    } else {
        console_error("[reliefnt] NVMe init rollback retained live DMA pci=%u:%u.%u\n",
                      controller->bus, controller->slot, controller->function);
    }
    return ret < 0 ? ret : -5;
}

static int nvme_prepare_prp(struct nvme_controller *controller,
                             uint64_t bytes, struct nvme_command *command)
{
    uint32_t pages;
    uint64_t page_phys;
    if (!controller || !command || !controller->io_buffer_phys ||
        !controller->prp_list || !controller->prp_list_phys ||
        !controller->io_buffer_pages || !bytes ||
        bytes > (uint64_t)controller->io_buffer_pages * NVME_PAGE_SIZE) {
        return -22;
    }
    pages = (uint32_t)((bytes + NVME_PAGE_SIZE - 1u) / NVME_PAGE_SIZE);
    command->prp1 = controller->io_buffer_phys;
    command->prp2 = 0;
    if (pages <= 1u) {
        return 0;
    }
    if (pages == 2u) {
        command->prp2 = controller->io_buffer_phys + NVME_PAGE_SIZE;
        return 0;
    }
    if (pages - 1u > NVME_MAX_PRP_ENTRIES) {
        return -7;
    }
    /* The command length determines the exact number of PRPs the device may
     * fetch. Overwrite every live entry; unused entries do not need a 4 KiB
     * clear on each request and are never exposed to caller memory. */
    page_phys = controller->io_buffer_phys + NVME_PAGE_SIZE;
    for (uint32_t i = 0; i < pages - 1u; ++i) {
        controller->prp_list[i] = page_phys + (uint64_t)i * NVME_PAGE_SIZE;
    }
    nvme_memory_barrier();
    command->prp2 = controller->prp_list_phys;
    return 0;
}

/** @brief Finish a retained read into current memory, or discard on cancellation.
 * @param c Task-locked controller. @param destination Current valid output, NULL to discard.
 * @param asynchronous Allow an execution-owned read to unwind while hardware runs.
 * @return Zero, -EAGAIN retaining request/DMA, or -EIO requiring STOP/recovery.
 */
static int nvme_pending_finish(struct nvme_controller *c,void *destination,bool asynchronous)
{
    uint32_t limit=asynchronous ? 128u : NVME_WAIT_SPINS;
    for(uint32_t i=0;i<limit;++i) {
        int rc=nvme_queue_poll(c);
        if(rc!=-11) {
            if(!rc && destination) {
                nvme_memory_barrier();
                storage_memcpy(destination,c->io_buffer,c->pending_read.bytes);
            }
            c->pending_read.active=false;
            return rc;
        }
        nvme_cpu_relax();
    }
    if(asynchronous && time_ticks()<c->pending_read.deadline) {
        if(c->irq_handle)storage_wait_hint(c->pending_read.deadline);
        return -11;
    }
    console_error("[nvme] read timeout pci=%u:%u.%u nsid=%u lba=%llu pid=%u\n",
        c->bus,c->slot,c->function,c->pending_read.nsid,
        (unsigned long long)c->pending_read.lba,c->pending_read.pid);
    return -5;
}

struct nvme_namespace {
    struct nvme_controller *controller;
    uint32_t nsid;
    struct block_device_registration registration;
};

/** @brief Submit or resume one DMA-owned namespace transfer under controller lock.
 * @param ns Registered namespace with immutable logical block geometry.
 * @param lba First logical block. @param count Number of logical blocks.
 * @param buffer Current valid CPU buffer; saved pointer is identity only.
 * @param write Nonzero stages and completes a synchronous write.
 * @return Zero, -EAGAIN for replayable read, or native errno.
 */
static int nvme_readwrite_once(const struct nvme_namespace *ns, uint64_t lba,
                               uint32_t count, void *buffer, bool write)
{
    struct nvme_controller *controller=ns->controller;
    const struct block_device_info *info=&ns->registration.info;
    struct nvme_command command;
    int ret;
    if (!controller->ready || !controller->io_buffer || !buffer ||
        !count || count>info->max_blocks || lba>=info->blocks || count>info->blocks-lba) {
        return -22;
    }
    uint32_t bytes=count*info->block_size;
    bool asynchronous=!write && storage_async_can_yield();
    if(controller->pending_read.active) {
        bool matches=!write && controller->pending_read.pid==sched_current_pid() &&
            controller->pending_read.nsid==ns->nsid && controller->pending_read.lba==lba &&
            controller->pending_read.bytes==bytes && controller->pending_read.identity==buffer;
        ret=nvme_pending_finish(controller,matches ? buffer : NULL,asynchronous);
        if(matches || ret)return ret;
    }
    if (write) {
        storage_memcpy(controller->io_buffer, buffer, (size_t)bytes);
        nvme_memory_barrier();
    }
    storage_memzero(&command, sizeof(command));
    command.cdw0 = write ? NVME_IO_WRITE : NVME_IO_READ;
    command.nsid = ns->nsid;
    command.cdw10 = (uint32_t)lba;
    command.cdw11 = (uint32_t)(lba >> 32);
    command.cdw12 = count - 1u;
    ret = nvme_prepare_prp(controller, bytes, &command);
    if (ret < 0) {
        return ret;
    }
    if(write)return nvme_submit_locked(controller,0,&command);
    ret=nvme_queue_issue(controller,&command);
    if(ret)return ret;
    controller->pending_read.active=true;controller->pending_read.nsid=ns->nsid;
    controller->pending_read.lba=lba;controller->pending_read.bytes=bytes;
    controller->pending_read.pid=sched_current_pid();controller->pending_read.identity=buffer;
    controller->pending_read.deadline=time_ticks()+5u*RELIEFNT_TICK_HZ;
    return nvme_pending_finish(controller,buffer,asynchronous);
}

/** @brief Serialize a namespace transfer and recover non-retryable command errors.
 * @param ns Stable pinned namespace. @param lba First logical block.
 * @param count Bounded nonzero logical block count.
 * @param buffer Current valid read/write bytes. @param write Nonzero for writes.
 * @return Zero, -EAGAIN retaining an owned read, or native errno. Transport and
 * execution ownership are supplied by caller; failed STOP retains all DMA.
 */
static int nvme_readwrite(const struct nvme_namespace *ns, uint64_t lba,
                          uint32_t count, void *buffer, bool write)
{
    struct nvme_controller *controller=ns->controller;
    int ret;
    kernel_spin_lock(&controller->lock);
    ret = nvme_readwrite_once(ns, lba, count, buffer, write);
    if (ret < 0 && ret != -11 && controller->ready) {
        /* A timed out command has no safe completion ownership. Rebuild both
         * queues, then retry once with a fresh command id and phase state. */
        if (nvme_reinitialize_controller(controller) == 0) {
            ret = nvme_readwrite_once(ns, lba, count, buffer, write);
        }
    }
    kernel_spin_unlock(&controller->lock);
    return ret;
}

/** @brief Drain prior reads then synchronously flush one namespace's write cache.
 * @param controller Stable pinned controller. @param nsid Nonzero namespace.
 * @return Zero or native errno after bounded recovery. Caller holds transport
 * and execution ownership; no registry lock or retired caller pointer is used.
 */
int nvme_flush_cache(struct nvme_controller *controller, uint32_t nsid)
{
    int ret;
    struct nvme_command command = {0};
    if (!controller || !controller->ready || !nsid) return -19;
    command.cdw0 = NVME_IO_FLUSH;
    command.nsid = nsid;
    kernel_spin_lock(&controller->lock);
    ret=controller->pending_read.active ? nvme_pending_finish(controller,NULL,false) : 0;
    if(!ret)ret = nvme_submit_locked(controller, 0, &command);
    if (ret < 0 && controller->ready && nvme_reinitialize_controller(controller) == 0) {
        ret = nvme_submit_locked(controller, 0, &command);
    }
    kernel_spin_unlock(&controller->lock);
    return ret;
}

/** @brief Identify a namespace's logical block geometry without protection metadata.
 * @param controller Stable initialized controller. @param nsid Namespace identity.
 * @param out_blocks Writable logical block count. @param out_block_size Writable block size in bytes.
 * @return Zero for usable media or negative errno. Outputs are only written on success.
 */
static int nvme_namespace_geometry(struct nvme_controller *controller, uint32_t nsid,
                                   uint64_t *out_blocks, uint32_t *out_block_size)
{
    uint64_t nsze;
    uint32_t format;
    uint32_t offset;
    uint16_t metadata_size;
    uint8_t lbads;
    int ret;
    if (!controller || !out_blocks || !out_block_size || !nsid) {
        return -22;
    }
    ret = nvme_identify(controller, nsid, NVME_IDENTIFY_NAMESPACE,
                        controller->identify_buffer, controller->identify_phys);
    if (ret < 0) {
        return ret;
    }
    nsze = (uint64_t)storage_get_u32(controller->identify_buffer) |
           ((uint64_t)storage_get_u32(controller->identify_buffer + 4u) << 32);
    uint8_t flbas=controller->identify_buffer[26u];
    format=(flbas&0x0fu)|((flbas&0x60u)>>1u);
    if (format > controller->identify_buffer[25u]) {
        return -5;
    }
    offset = 128u + format * 4u;
    metadata_size = (uint16_t)(controller->identify_buffer[offset] |
                               ((uint16_t)controller->identify_buffer[offset + 1u] << 8));
    lbads = controller->identify_buffer[offset + 2u];
    if (!nsze || lbads<9u || lbads>12u || metadata_size != 0u) {
        console_warn("[reliefnt] NVMe namespace %u skipped: sectors=%llu lbads=%u metadata=%u\n",
                       nsid, (unsigned long long)nsze, lbads, metadata_size);
        return -95;
    }
    *out_blocks = nsze;
    *out_block_size = 1u << lbads;
    return 0;
}

/** @brief Read a namespace extent through controller-owned PRP/DMA backing.
 * @param context Stable owned namespace. @param first First sector.
 * @param count Validated sectors. @param buffer Current writable kernel bytes.
 * @return Zero or native errno. Caller pins exact block/code and transport;
 * controller lock serializes queues, no registry lock spans native commands.
 */
static int nvme_block_read(void *context,uint64_t first,uint32_t count,void *buffer)
{
    return nvme_readwrite(context,first,count,buffer,false);
}
/** @brief Write one validated namespace extent from current readable kernel bytes.
 * @param context Stable owned namespace. @param first First sector.
 * @param count Nonzero sectors. @param buffer Readable current extent.
 * @return Zero or native errno; queue/DMA exclusion and exact code are pinned
 * by caller, no registry lock spans hardware, caller memory is never DMA.
 */
static int nvme_block_write(void *context,uint64_t first,uint32_t count,const void *buffer)
{
    return nvme_readwrite(context,first,count,(void *)buffer,true);
}
/** @brief Flush one registered namespace after filesystem writeback completes.
 * @param context Stable owned namespace under exact block/code lifetime.
 * @return Zero or native errno; caller owns transport exclusion, no registry
 * lock spans completion. The controller serializes its native queue internally.
 */
static int nvme_block_flush(void *context)
{
    struct nvme_namespace *ns=context;return nvme_flush_cache(ns->controller,ns->nsid);
}
/** @brief Drain/discard this task's retained read without touching its old buffer.
 * @param context Stable namespace. @param pid Exiting owner identity.
 * Caller holds transport exclusion; failed drain resets or retains live DMA.
 */
static void nvme_block_cancel(void *context,uint32_t pid)
{
    struct nvme_controller *c=((struct nvme_namespace *)context)->controller;
    kernel_spin_lock(&c->lock);
    if(c->pending_read.active && c->pending_read.pid==pid && nvme_pending_finish(c,NULL,false))
        (void)nvme_reinitialize_controller(c);
    kernel_spin_unlock(&c->lock);
}
static const struct block_device_operations nvme_operations={
    .read=nvme_block_read,.write=nvme_block_write,.flush=nvme_block_flush,.cancel=nvme_block_cancel};

/** @brief Release one namespace only after its registration and controller drain.
 * @param context Owned heap namespace, consumed once by owner final release.
 * Execution cleanup task, no native I/O or callback. Controller backing has its
 * own ledger entry and remains valid through all namespace release callbacks.
 */
static void nvme_namespace_release(void *context) {kernel_free(context);}

/** @brief Identify and register a namespace independently of filesystem presence.
 * @param controller Stable initialized controller with cleanup already owned.
 * @param nsid Nonzero NVMe namespace identity.
 * @return Zero for absent/incompatible or successfully published namespaces;
 * negative allocation/registration errno triggers complete native init rollback.
 * Init task, no module self-pin; immutable scalar geometry precedes admission.
 */
static int nvme_register_namespace(struct nvme_controller *controller,uint32_t nsid)
{
    uint64_t blocks;
    uint32_t block_size;
    if(nvme_namespace_geometry(controller,nsid,&blocks,&block_size)<0)return 0;
    struct nvme_namespace *ns=kernel_malloc(sizeof(*ns));if(!ns)return -12;
    *ns=(struct nvme_namespace){.controller=controller,.nsid=nsid,.registration={
        .info={.device=block_device_allocate_number(false),.blocks=blocks,.block_size=block_size,
            .max_blocks=controller->max_bytes/block_size,.flags=BLOCK_DEVICE_SWAP_SAFE,
            .transport=STORAGE_TRANSPORT_NVME,
            .bus=controller->bus,.slot=controller->slot,.function=controller->function,
            .port=nsid<256 ? nsid : 255,.controller=controller->controller_index,.namespace_id=nsid},
        .operations=&nvme_operations,.context=ns,.owner=THIS_MODULE}};
    storage_copy_text(ns->registration.info.model,sizeof(ns->registration.info.model),controller->model);
    int rc=module_add_resource(THIS_MODULE,NULL,nvme_namespace_release,ns);
    if(rc){kernel_free(ns);return rc;}
    rc=register_block_device(&ns->registration);
    if(rc && !THIS_MODULE)kernel_free(ns);
    if(!rc)console_info("[nvme] registered pci=%u:%u.%u nsid=%u blocks=%llu block_size=%u model=%s\n",
        controller->bus,controller->slot,controller->function,nsid,(unsigned long long)blocks,block_size,controller->model);
    return rc;
}

/** @brief STOP one controller while retaining all pages and BAR on failure.
 * @param context Stable controller, admission/users already closed.
 * @return Zero or native STOP errno, including repeated EN=0/RDY=1 waits.
 * Cleanup under execution ownership, no module/registry lock across MMIO wait.
 */
static int nvme_controller_stop(void *context)
{
    struct nvme_controller *controller=context;
    if(!controller->mmio)return 0;
    nvme_interrupt_stop(controller);
    int rc=nvme_disable_controller(controller);
    if(!rc) {
        uint16_t command=pci_config_read16(controller->bus,controller->slot,controller->function,4);
        pci_config_write16(controller->bus,controller->slot,controller->function,4,command&~4u);
    }
    return rc;
}
/** @brief Release exact owned queue/data pages and BAR only after successful STOP.
 * @param context Owned static controller slot, consumed/reset after all namespace
 * registrations/users/callbacks drain. Cleanup task, no allocation/native I/O;
 * failed quiesce never reaches this callback or frees a live queue/PRP pointer.
 */
static void nvme_controller_release(void *context)
{
    struct nvme_controller *controller=context;
    if(!controller->mmio)return;
    (void)nvme_release_controller_memory(controller);
    pci_unmap_mmio((void *)controller->mmio,NVME_MMIO_BYTES);
    storage_memzero(controller,sizeof(*controller));
}

/** @brief Probe one PCI controller into a free, nonquarantined native slot.
 * @param bus PCI bus number.
 * @param slot PCI slot number.
 * @param function PCI function number.
 * @return Zero or native allocation/probe errno; no filesystem callbacks.
 * Caller serializes discovery before tasks/AP I/O. Failed STOP retains its slot;
 * later controllers never overwrite live queue pointers, even after init fails.
 */
static int nvme_probe_controller(uint8_t bus,uint8_t slot,uint8_t function)
{
    struct nvme_controller *controller;
    uint32_t bar0;
    uint32_t bar1 = 0;
    uint64_t bar_phys;
    uint16_t pci_command;
    uint32_t start_nsid = 0;
    uint32_t namespace_ids_seen = 0;
    uint8_t finished = 0;
    uint8_t list_failed = 0;
    int ret;

    uint32_t controller_index = 0;
    while (controller_index < NVME_MAX_CONTROLLERS &&
           g_nvme_controllers[controller_index].mmio) ++controller_index;
    if (controller_index == NVME_MAX_CONTROLLERS) return -19;
    bar0 = pci_config_read32(bus, slot, function, 0x10);
    if (!bar0 || (bar0 & 1u) != 0) {
        console_error("[reliefnt] NVMe pci=%u:%u.%u has no memory BAR0\n", bus, slot, function);
        return -19;
    }
    if (((bar0 >> 1) & 3u) == 2u) {
        bar1 = pci_config_read32(bus, slot, function, 0x14);
    } else if (((bar0 >> 1) & 3u) != 0u) {
        return -19;
    }
    bar_phys = ((uint64_t)bar1 << 32) | (bar0 & ~0x0fu);
    if (!bar_phys) return -19;
    controller = &g_nvme_controllers[controller_index];
    storage_memzero(controller, sizeof(*controller));
    controller->bus = bus;
    controller->slot = slot;
    controller->function = function;
    controller->controller_index = (uint16_t)controller_index;
    pci_command = pci_config_read16(bus, slot, function, 0x04);
    pci_config_write16(bus, slot, function, 0x04,
                       (uint16_t)((pci_command | 0x0002u) & ~0x0004u));
    controller->mmio = pci_map_mmio(bar_phys, NVME_MMIO_BYTES);
    if (!controller->mmio) {
        console_error("[reliefnt] NVMe BAR mapping failed pci=%u:%u.%u physical=0x%llx\n",
                      bus, slot, function, (unsigned long long)bar_phys);
        storage_memzero(controller, sizeof(*controller));
        return -19;
    }
    ret=module_add_resource(THIS_MODULE,nvme_controller_stop,nvme_controller_release,controller);
    if(ret){pci_unmap_mmio((void *)controller->mmio,NVME_MMIO_BYTES);storage_memzero(controller,sizeof(*controller));return ret;}
    kernel_spin_init(&controller->lock);
    kernel_spin_init(&controller->completion_lock);
    ret = nvme_initialize_controller(controller);
    if (ret < 0) {
        console_error("[reliefnt] NVMe controller init failed pci=%u:%u.%u ret=%d\n",
                       bus, slot, function, ret);
        if(!THIS_MODULE && !nvme_controller_stop(controller))nvme_controller_release(controller);
        return ret;
    }
    controller->present = 1;

    for (uint32_t page = 0; page < NVME_MAX_NAMESPACE_SCAN_PAGES && !finished; ++page) {
        ret = nvme_identify(controller, start_nsid, NVME_IDENTIFY_ACTIVE_NAMESPACE_LIST,
                            controller->namespace_list, controller->namespace_list_phys);
        if (ret < 0) {
            console_error("[reliefnt] NVMe active namespace list failed pci=%u:%u.%u ret=%d\n",
                           bus, slot, function, ret);
            list_failed = 1;
            break;
        }
        for (uint32_t index = 0; index < NVME_PAGE_SIZE / sizeof(uint32_t); ++index) {
            uint32_t nsid = storage_get_u32(controller->namespace_list + index * 4u);
            if (!nsid) {
                finished = 1;
                break;
            }
            if (nsid <= start_nsid || nsid > controller->namespace_count) {
                finished = 1;
                break;
            }
            start_nsid = nsid;
            ++namespace_ids_seen;
            ret=nvme_register_namespace(controller,nsid);if(ret)return ret;
        }
        if (start_nsid >= controller->namespace_count) {
            finished = 1;
        }
    }
    if (list_failed && namespace_ids_seen == 0 && controller->namespace_count != 0) {
        uint32_t limit = min_u32(controller->namespace_count, 256u);
        console_info("[reliefnt] NVMe using bounded namespace scan pci=%u:%u.%u nn=%u\n",
                       bus, slot, function, controller->namespace_count);
        for (uint32_t nsid = 1; nsid <= limit; ++nsid) {
            ret=nvme_register_namespace(controller,nsid);if(ret)return ret;
        }
    }
    return 0;
}

/** @brief Discover/register NVMe devices in early builtin or native module init.
 * @return Zero when absent/successful, or first controller error triggering
 * native owner rollback. Init task after MM/IRQ setup, no root/filesystem code.
 * No registration self-pins its owner; COMING admission remains closed.
 */
int nvme_probe_all(void)
{
    int first=0;
    for(unsigned bus=0;bus<256;++bus)for(unsigned slot=0;slot<32;++slot)for(unsigned fn=0;fn<8;++fn) {
        struct pci_device device;
        if(pci_read_device(bus,slot,fn,&device)){if(!fn)break;continue;}
        if(device.class_code==ATA_CLASS_MASS_STORAGE && device.subclass==ATA_SUBCLASS_NVM && device.prog_if==ATA_PROGIF_NVME) {
            int rc=nvme_probe_controller(bus,slot,fn);if(rc && !first)first=rc;
        }
    }
    return first;
}

#define _POSIX_C_SOURCE 200809L
#include <reliefnt/console.h>
#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "ahci_memory_fixture.h"
#include "../../block/core/storage_internal.h"
#include "../../block/core/storage_state_data.c"

static int task_file_errors;
static int timeouts;
static uint32_t fixture_pid=7;
bool storage_async_can_yield(void) { return storage_io_async_context; }
void storage_memzero(void *out, size_t n) { memset(out, 0, n); }
uint64_t time_ticks(void) { return 1; }
uint32_t sched_current_pid(void) { return fixture_pid; }
void storage_release_task_io(uint32_t pid) { (void)pid; }
static void fixture_console_vprintf(const char *format, va_list arguments)
{
    if (strstr(format, "ahci %s")) {
        const char *reason = va_arg(arguments, const char *);
        task_file_errors += !strcmp(reason, "task-file error");
        timeouts += strstr(reason, "timeout") != NULL;
    }
}

void console_printf(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    fixture_console_vprintf(format, arguments);
    va_end(arguments);
}

void console_log(enum console_log_level level, const char *format, ...)
{
    (void)level;
    va_list arguments;
    va_start(arguments, format);
    fixture_console_vprintf(format, arguments);
    va_end(arguments);
}

#include "../../drivers/storage/ahci/storage_ahci.c"
#include <reliefnt/pci_irq.h>

void kernel_spin_lock_irqsave(struct kernel_spinlock *lock,uint64_t *flags)
{ *flags=0;assert(!lock->state);lock->state=1; }
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock,uint64_t flags)
{ (void)flags;assert(lock->state);lock->state=0; }
static unsigned notifications;
void storage_completion_notify(void) { ++notifications; }
void storage_wait_hint(uint64_t deadline) { assert(deadline>time_ticks()); }
static void (*irq_handler)(void *);
static void *irq_context;
int pci_request_irq(const struct reliefos_driver_pci_device *dev,void (*handler)(void *),void *arg,uint32_t *out)
{ (void)dev;irq_handler=handler;irq_context=arg;*out=1;return 0; }
void pci_free_irq(uint32_t handle) { assert(handle==1); }

/* Model hardware completing an already-issued slot after synchronous polling
 * begins. These are fake MMIO registers, not a hardware or guest test. */
struct fixture_completion {struct ahci_hba_port *port; bool fail;};
static void *fixture_complete_later(void *argument)
{
    struct fixture_completion *completion=argument;
    struct timespec delay={.tv_nsec=1000000};nanosleep(&delay,NULL);
    if(completion->fail)completion->port->is=AHCI_PORT_IS_TFES;
    else completion->port->ci=0;
    return NULL;
}

/* A non-boot port has a live link but no signature until it receives a D2H
 * Register FIS. Drive that event at a deterministic point in the real wait. */
static struct ahci_hba_port *signature_port;
static uint32_t fixture_signature;
static bool wait_for_comreset, comreset_seen;
static uint32_t pm_ticks;

bool power_acpi_pm_timer_read(uint32_t *count, uint32_t *mask)
{
    assert(signature_port && (signature_port->cmd & AHCI_PORT_CMD_FRE));
    assert(!(signature_port->cmd & AHCI_PORT_CMD_ST));
    assert(signature_port->clb && signature_port->fb && !signature_port->ci);
    *mask = 0xffffffu;
    pm_ticks += 4000; /* Just over one millisecond, including a test wrap. */
    *count = pm_ticks & *mask;
    if ((signature_port->sctl & AHCI_PORT_DET_MASK) == AHCI_PORT_SCTL_COMRESET) {
        comreset_seen = true;
    } else if (fixture_signature && (!wait_for_comreset || comreset_seen)) {
        signature_port->sig = fixture_signature;
        signature_port->tfd = 0x50;
    }
    return true;
}

static void test_first_signature(void)
{
    const uint32_t signatures[] = {AHCI_PORT_SIG_ATA, AHCI_PORT_SIG_ATAPI, 0};
    for (unsigned i = 0; i < sizeof(signatures) / sizeof(signatures[0]); ++i) {
        struct ahci_hba_port port = {
            .ssts = 0x113, .sctl = 0x300, .tfd = 0x7f, .sig = UINT32_MAX,
        };
        bool optical = false;
        signature_port = &port;
        fixture_signature = signatures[i];
        wait_for_comreset = i != 0;
        comreset_seen = false;
        pm_ticks = 0xffef00;
        int result = ahci_probe_port(&port, UINT32_MAX, &optical);
        assert(comreset_seen == wait_for_comreset && port.sctl == 0x300);
        if (fixture_signature) {
            assert(!result && optical == (i == 1));
            assert((port.cmd & (AHCI_PORT_CMD_FRE | AHCI_PORT_CMD_ST)) ==
                   (AHCI_PORT_CMD_FRE | AHCI_PORT_CMD_ST));
            assert(!ahci_release_ports());
        } else {
            assert(result == -ETIMEDOUT);
            assert(!(port.cmd & (AHCI_PORT_CMD_FRE | AHCI_PORT_CMD_ST)));
        }
        assert(!ahci_dma_find(&port) && !port.fb && !port.clb);
        assert(!heap_objects && allocated == freed);
    }
    signature_port = NULL;
    puts("AHCI first signature: FRE before ST, ATA/ATAPI, bounded COMRESET and timeout cleanup PASS");
}

int main(void)
{
    test_first_signature();
    struct ahci_hba_port port = {0};
    for (int asynchronous = 0; asynchronous < 2; ++asynchronous) {
        storage_io_async_context = asynchronous;
        port.ci = 1;
        port.is = AHCI_PORT_IS_TFES;
        ahci_pending_command.port = &port;
        ahci_pending_command.active = 1;
        ahci_pending_command.start_tick = 1;
        assert(ahci_pending_poll(NULL) == -5);
        assert(!ahci_pending_command.active);
        assert(port.ci == 1); /* Software must not clear a hardware-owned bit. */
        assert(!timeouts && task_file_errors == asynchronous + 1);
    }
    port.ci = 0;
    port.is = 0;
    ahci_pending_command.port = &port;
    ahci_pending_command.active = 1;
    assert(ahci_pending_poll(NULL) == 0 && !ahci_pending_command.active);
    port.ci = 1;
    ahci_pending_command.port = &port;
    ahci_pending_command.active = 1;
    ahci_pending_command.start_tick = 1;
    assert(ahci_pending_poll(NULL) == -RELIEFOS_EAGAIN && ahci_pending_command.active);
    ahci_pending_clear();
    assert(!ahci_setup_port(&port, UINT32_MAX));
    struct ahci_port_dma *dma = ahci_dma_find(&port);
    assert(dma && port.clb == dma->descriptors.physical && !port.clbu);
    assert((((uint64_t)port.fbu << 32) | port.fb) == dma->descriptors.physical + AHCI_DMA_FIS_OFFSET);
    port.ci = 0; port.is = 0; /* Hardware boundary after W1C/completion. */
    char current[513], expected[512];
    memset(current, 0x7b, sizeof(current)); memset(expected, 0x2a, sizeof(expected));
    assert(!ahci_prepare_command(dma, AHCI_READ, 99, 1, current + 1));
    memcpy(dma->data.cpu, expected, 512);
    /* Deliberately stale identity: the poll function must not dereference it. */
    ahci_pending_command = (struct ahci_pending_command){ .active = 1,
        .port = &port, .dma = dma, .buffer = (void *)(uintptr_t)1, .owner_pid = 7 };
    assert(!ahci_pending_poll(current + 1));
    assert(current[0] == 0x7b && !memcmp(current + 1, expected, 512));
    assert(!dma->data.busy && !ahci_pending_command.active);

    assert(!ahci_prepare_command(dma, AHCI_READ, 99, 1, current + 1));
    ahci_pending_command = (struct ahci_pending_command){ .active = 1,
        .port = &port, .dma = dma, .buffer = (void *)(uintptr_t)1, .owner_pid = 7 };
    ahci_cancel_task(7); /* Discard completed data, never copy to address 1. */
    assert(!dma->data.busy && !ahci_pending_command.active);

    assert(!ahci_prepare_command(dma, AHCI_PACKET_READ, 2, 32, current));
    struct ahci_cmd_table *table = ahci_dma_table(dma);
    assert(table->acmd[0] == SCSI_CMD_READ10 && table->acmd[5] == 2 && table->acmd[8] == 32);
    assert(table->prdt[0].dbc == 65535);
    assert(!dma_buffer_end(&dma->data, NULL, true));
    assert(!ahci_prepare_command(dma,AHCI_PACKET_CAPACITY,0,1,current));
    assert(table->acmd[0]==0x25 && !table->acmd[8] && table->prdt[0].dbc==7);
    assert(!dma_buffer_end(&dma->data,NULL,true));
    /* The existing backing supports a complete 64 KiB ATA command. Exercise
     * real public request admission/resume plus FIS/PRDT at the last valid LBA,
     * while modelling MMIO completion explicitly rather than RAM W1C writes. */
    {
        assert(AHCI_MAX_SECTORS==128 && dma->data.capacity==65536);
        const uint64_t last_range=(1ull<<48)-128u;
        unsigned char *large=malloc(65538),*source=malloc(65538);
        assert(large && source);
        memset(large,0x71,65538);
        for(unsigned i=0;i<65538;++i)source[i]=(unsigned char)(i*7u+i/263u);
        assert(!ahci_prepare_command(dma,AHCI_READ,last_range,128,large+1));
        struct fis_reg_h2d *fis=(void *)table->cfis;
        assert(fis->command==ATA_CMD_READ_DMA_EXT && fis->countl==128 && !fis->counth);
        uint64_t encoded_lba=(uint64_t)fis->lba0|(uint64_t)fis->lba1<<8|
            (uint64_t)fis->lba2<<16|(uint64_t)fis->lba3<<24|
            (uint64_t)fis->lba4<<32|(uint64_t)fis->lba5<<40;
        assert(encoded_lba==last_range && table->prdt[0].dbc==65535);
        ahci_pending_command=(struct ahci_pending_command){.active=1,.port=&port,.dma=dma,
            .buffer=large+1,.owner_pid=fixture_pid,.lba=last_range,
            .sector_count=128,.operation=AHCI_READ,.start_tick=1};
        port.ci=1;port.is=0;storage_io_async_context=true;
        assert(ahci_read_lba_retry(&port,last_range,128,large+1)==-RELIEFOS_EAGAIN);
        assert(dma->data.busy && ahci_pending_command.active && large[1]==0x71);
        assert(ahci_read_lba_retry(&port,last_range,129,large+1)==-22);
        assert(ahci_read_lba_retry(&port,last_range+1u,128,large+1)==-22);
        assert(ahci_pending_command.active && port.ci==1);
        memcpy(dma->data.cpu,source+1,65536);port.ci=0;
        assert(!ahci_read_lba_retry(&port,last_range,128,large+1));
        assert(!memcmp(large+1,source+1,65536) && large[0]==0x71 && large[65537]==0x71);
        assert(!dma->data.busy && !ahci_pending_command.active);
        assert(!ahci_prepare_command(dma,AHCI_WRITE,last_range,128,source+1));
        assert(fis->command==ATA_CMD_WRITE_DMA_EXT && fis->countl==128 && !fis->counth);
        assert(table->prdt[0].dbc==65535 && !memcmp(dma->data.cpu,source+1,65536));
        ahci_pending_command=(struct ahci_pending_command){.active=1,.port=&port,.dma=dma,
            .buffer=source+1,.owner_pid=fixture_pid,.lba=last_range,.write=1,
            .sector_count=128,.operation=AHCI_WRITE,.start_tick=1};
        assert(!ahci_write_lba_retry(&port,last_range,128,source+1));
        assert(!dma->data.busy && !ahci_pending_command.active);
        assert(ahci_write_lba_retry(&port,0,129,source+1)==-22);
        free(large);free(source);
    }
    /* Once a write was issued it must finish synchronously even if the caller
     * accidentally retained read-replay admission. No write may be replayed. */
    {
        assert(!ahci_prepare_command(dma,AHCI_WRITE,100,1,current));
        ahci_pending_command=(struct ahci_pending_command){.active=1,.port=&port,.dma=dma,
            .write=1,.owner_pid=7,.operation=AHCI_WRITE,.sector_count=1};
        port.ci=1;port.is=0;storage_io_async_context=true;
        struct fixture_completion write_completion={.port=&port};pthread_t write_hardware;
        assert(!pthread_create(&write_hardware,NULL,fixture_complete_later,&write_completion));
        assert(!ahci_pending_poll(NULL));
        assert(!pthread_join(write_hardware,NULL));
        assert(!dma->data.busy && !ahci_pending_command.active);
    }
    /* Deferred cleanup may execute as the real idle PID. Forced synchronous
     * completion still owns its DMA and must not be cancelled as PID 7. */
    fixture_pid=0;storage_io_async_context=false;
    assert(!ahci_prepare_command(dma, AHCI_READ, 99, 1, current+1));
    memcpy(dma->data.cpu,expected,512);
    ahci_pending_command=(struct ahci_pending_command){.active=1,.port=&port,.dma=dma,
        .buffer=current+1,.owner_pid=0,.lba=99,.sector_count=1,.operation=AHCI_READ};
    assert(ahci_pending_matches(&port,99,1,current+1,AHCI_READ));
    ahci_cancel_task(7);
    assert(ahci_pending_command.active && dma->data.busy);
    port.ci=1;port.is=0;
    struct fixture_completion completion={.port=&port};pthread_t hardware;
    assert(!pthread_create(&hardware,NULL,fixture_complete_later,&completion));
    assert(!ahci_transfer_once(&port,AHCI_READ,99,1,current+1));
    assert(!pthread_join(hardware,NULL));
    assert(!ahci_pending_command.active && !dma->data.busy && !memcmp(current+1,expected,512));
    assert(!ahci_prepare_command(dma, AHCI_IDENTIFY, 0, 1, current));
    assert(((struct fis_reg_h2d *)(void *)table->cfis)->command == ATA_CMD_IDENTIFY_DEVICE);
    ahci_pending_command = (struct ahci_pending_command){ .active = 1,
        .port = &port, .dma = dma, .buffer = current, .owner_pid = 0,
        .operation = AHCI_IDENTIFY, .sector_count = 1 };
    port.ci = 1; port.is = 0;completion.fail=true;
    assert(!pthread_create(&hardware,NULL,fixture_complete_later,&completion));
    assert(ahci_transfer_once(&port,AHCI_IDENTIFY,0,1,current) == -5 && !ahci_pending_command.active);
    assert(!pthread_join(hardware,NULL));
    assert(dma->data.busy && dma->quarantined && port.ci == 1);
    port.cmd = AHCI_PORT_CMD_CR | AHCI_PORT_CMD_FR | AHCI_PORT_CMD_ST | AHCI_PORT_CMD_FRE;
    unsigned before = freed;
    assert(ahci_release_ports() == -5);
    assert(freed == before && ahci_dma_find(&port) == dma && dma->data.busy);
    port.cmd = 0; /* External hardware STOP finally acknowledged. */
    assert(!ahci_release_ports() && !ahci_dma_find(&port));
    /* Fake RAM needs an explicit hardware-side W1C effect. The assertion is
     * about preserved evidence after the real ISR acknowledges PxIS, not about
     * treating RAM's write of ones as an emulation of the device register. */
    struct ahci_hba_mem hba={0};
    struct ahci_controller controller={.abar=&hba,.implemented=1};
    assert(!ahci_setup_port(&hba.ports[0],UINT32_MAX));
    controller.ports[0]=ahci_dma_find(&hba.ports[0]);
    ahci_interrupt_start(&controller);
    assert(controller.irq_handle && hba.ports[0].ie==AHCI_IRQ_MASK);
    hba.is=1;hba.ports[0].is=AHCI_PORT_IS_TFES;
    irq_handler(irq_context);
    hba.is=0;hba.ports[0].is=0; /* Model the hardware W1C result. */
    assert(notifications==1 && (ahci_interrupt_status(&hba.ports[0])&AHCI_PORT_IS_TFES));
    ahci_interrupt_begin(controller.ports[0]);hba.ports[0].is=0;
    assert(!ahci_interrupt_status(&hba.ports[0]));
    irq_handler(irq_context);assert(notifications==1);
    ahci_interrupt_stop(&controller);
    assert(!controller.irq_handle && !hba.ports[0].ie && !(hba.ghc&2));
    assert(!ahci_release_ports());
    assert(!heap_objects && allocated == freed);
    puts("AHCI completion: 64 KiB ATA FIS/PRDT/bounds, retry/cancel, real owned DMA/IDENTIFY/ATAPI, failed STOP retention PASS");
}

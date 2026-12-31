/* Test-only white-box composition of the separately built production units. */
#ifndef RELIEFNT_TEST_MODULE_SCHEDULER_H
#define RELIEFNT_TEST_MODULE_SCHEDULER_H
#include <reliefnt/types.h>
#include <linux/fcntl.h>
#ifndef RELIEFNT_TEST_SCHED_CLOCK
/* Most scheduler fixtures deliberately model the legacy clock fallback. */
bool power_acpi_pm_timer_read(uint32_t *count, uint32_t *mask)
{ (void)count; (void)mask; return false; }
#endif
#ifndef RELIEFNT_TEST_RESCHEDULE_IPI
/* Fixtures without an interrupt controller retain the real scheduler state
 * transitions; sched_wakeup_test supplies a recording IPI backend instead. */
void smp_send_reschedule(uint32_t cpu) { (void)cpu; }
#endif
#ifdef RELIEFNT_TEST_EXEC_EXIT_BOUNDARY
static void fixture_exec_other_exit(uint32_t pid, uint64_t code);
#define sched_exit fixture_exec_other_exit
#endif
#include "../../../kernel/sched/exec.c"
#ifdef RELIEFNT_TEST_EXEC_EXIT_BOUNDARY
#undef sched_exit
#endif
#include "../../../kernel/sched/task.c"
#include "../../../kernel/sched/core.c"
#include "../../../kernel/sched/fair.c"
#include "../../../kernel/sched/fs.c"
#include "../../../kernel/sched/identity.c"
#include "../../../kernel/user_namespace.c"
#include "../../../kernel/utsname.c"
#include "../../../net/core/net_namespace.c"
#include "../../../net/ipv6/state.c"
#include "../../../kernel/sched/user_namespace_task.c"
#include "../../../kernel/sched/tables.c"
#include "../../../kernel/sched/lookup.c"
#include "../../../kernel/sched/session.c"
#include "../../../kernel/sched/accounting.c"
#include "../../../kernel/sched/clone.c"
#include "../../../kernel/sched/signal.c"
#include "../../../kernel/sched/timers.c"
#include "../../../kernel/sched/wait.c"
#include "../../../fs/vfs/mount_tree.c"
#endif

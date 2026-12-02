/* SPDX-License-Identifier: Apache-2.0 */
/** @file
 * @brief Exercise real wait event ownership through swap preparation.
 * The scheduler and syscall dispatcher are production code. Swap, IRQ state,
 * and deferred futex cleanup are controlled host models, not a guest runtime.
 */
#define main inherited_wait_exit_logging_main
#include "task_exit_logging_test.c"
#undef main
#include <reliefnt/swap.h>
#include <reliefnt/syscall_internal.h>
#include <linux/resource.h>
#include <linux/wait.h>

static int cleanup_result=1;
static uintptr_t swapped,invalid;
static bool contended;
static unsigned prepares;
static struct task_file waited_pidfd;

/* Only the wait front door for this fixture's one pidfd is modeled. A
 * blocking poll queue registration is outside these usercopy controls. */
struct task_file *task_file_for_io(struct task *task, int fd)
{ assert(task && fd == 7); return &waited_pidfd; }
uint64_t kernel_poll_readiness_generation(void) { return 0; }
int kernel_poll_wait_current(uint64_t generation, uint64_t deadline)
{ (void)generation; (void)deadline; abort(); }
uint64_t time_ticks(void) { return 100; }

bool kernel_execution_is_outermost(void) { return execution_lock_depth==1; }
int futex_task_exit_step(struct task *task)
{ assert(task && !scheduler_lock_depth);return cleanup_result; }
int syscall_unshare_task_files(struct task *task) { assert(task);return 0; }
void kernel_signal_detach_process(struct task *task) { assert(task); }
bool user_range_writable(uint64_t address,uint64_t size)
{ return address>=4096 && size<=UINT64_MAX-address && address!=swapped && address!=invalid; }
int swap_prepare_user_range(struct task *task,uint64_t address,uint64_t size,bool write)
{
    assert(task && write && !scheduler_lock_depth && execution_lock_depth==1 &&
           size<=sizeof(struct linux_rusage));
    ++prepares;
    if(address==invalid)return -LINUX_EFAULT;
    if(address==swapped) {
        if(contended)return SWAP_STORAGE_CONTENDED;
        swapped=0;
    }
    return 0;
}

int64_t syscall_legacy_process(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t);
static struct task *wait_fixture_task(uint32_t pid)
{
    struct task *old=fixture_task(pid,"wait-fixture");
    struct sched_task_object *object=calloc(1,sizeof(*object));assert(object);
    object->task=*old;free(old);return &object->task;
}

/** @brief Give the parent a nonidentity UID map using the real controls. */
static void map_wait_namespace(struct task *parent)
{
    struct task root = {.cap_effective = (UINT64_C(1) << (CAP_LAST_CAP + 1)) - 1};
    struct user_namespace_file control;
    uint32_t written;
    const char map[] = "40 1000 8\n";
    assert(!user_namespace_create(&root, &parent->user_ns));
    assert(!user_namespace_file_open(parent->user_ns, &root, USER_NAMESPACE_UID_MAP, true, &control));
    assert(!user_namespace_file_write(&control, &root, 0, map, sizeof(map) - 1, &written));
    user_namespace_file_close(&control);
}

/** @brief Exercise the real pidfd wait front door across both output buffers. */
static void check_pidfd_wait_swap(struct task *child)
{
    child->pid = 51;
    child->uid = 1002;
    child->parent_pid = 50;
    child->state = TASK_EXITED;
    child->flags = TASK_FLAG_WAITABLE_CHILD | TASK_FLAG_RESOURCES_RELEASED;
    struct task_identity *identity;
    uint64_t ino;
    sched_task_identity_bind(child, sched_task_identity_prepare());
    identity = child->identity_token;
    assert(!sched_task_pidfd_get(identity, &ino));
    waited_pidfd = (struct task_file){.kind = TASK_FILE_KIND_PIDFD,
                                    .aux = (uintptr_t)identity, .aux2 = ino};
    struct linux_siginfo info = {0};
    struct linux_rusage usage = {.ru_utime = {-1, -1}};
    const uintptr_t siginfo = (uintptr_t)&info, rusage = (uintptr_t)&usage;
    assert(!syscall_legacy_process(LINUX_SYS_WAITID, LINUX_P_PIDFD, 7, siginfo,
                                   LINUX_WEXITED | LINUX_WNOWAIT, 0, 0));
    assert(info.fields.child.uid == 42 && child->pid == 51 && child->uid == 1002);
    child->uid = 9000;
    assert(!syscall_legacy_process(LINUX_SYS_WAITID, LINUX_P_PIDFD, 7, siginfo,
                                   LINUX_WEXITED | LINUX_WNOWAIT, 0, 0));
    assert(info.fields.child.uid == 65534 && child->uid == 9000);
    child->uid = 1002;
    info = (struct linux_siginfo){0};
    contended = true;
    swapped = rusage;
    assert(syscall_legacy_process(LINUX_SYS_WAITID, LINUX_P_PIDFD, 7, siginfo,
                                  LINUX_WEXITED, rusage, 0) == KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(child->pid == 51 && !info.signo && usage.ru_utime.tv_sec == -1);
    swapped = siginfo;
    assert(syscall_legacy_process(LINUX_SYS_WAITID, LINUX_P_PIDFD, 7, siginfo,
                                  LINUX_WEXITED, rusage, 0) == KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(child->pid == 51 && !info.signo && usage.ru_utime.tv_sec == -1);
    swapped = 0;
    contended = false;
    invalid = rusage;
    assert(syscall_legacy_process(LINUX_SYS_WAITID, LINUX_P_PIDFD, 7, siginfo,
                                  LINUX_WEXITED, rusage, 0) == -LINUX_EFAULT);
    assert(child->pid == 0 && !sched_task_identity_task(identity) && !info.signo);
    invalid = 0;
    waited_pidfd = (struct task_file){0};
    sched_task_pidfd_put(identity);
}

#ifdef TASK8_WAIT_FRAME_TEST
int inherited_task8_wait_swap_main(void)
#else
int main(void)
#endif
{
    struct task *parent=wait_fixture_task(50),*child=wait_fixture_task(51),*peer=wait_fixture_task(52);
    peer->tgid=50;
    struct task *table[]={parent,child,peer};install_tasks(table,3);current_pid[0]=50;
    parent->state=TASK_RUNNING;child->parent_pid=50;child->state=TASK_EXITED;
    child->exit_code=7;child->flags|=TASK_FLAG_RESOURCES_RELEASED;
    execution_lock_depth=1;interrupts_enabled=false;
    map_wait_namespace(parent);
    child->uid = 1002;
    int status=-1;swapped=(uintptr_t)&status;contended=true;
    assert(syscall_legacy_process(LINUX_SYS_WAIT4,51,(uintptr_t)&status,0,0,0,0)==KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(child->pid==51 && status==-1);
    /* Cancellation owns no event: a later wait still sees this child. */
    contended=false;
    assert(syscall_legacy_process(LINUX_SYS_WAIT4,51,(uintptr_t)&status,0,0,0,0)==51);
    assert(child->pid==0 && status==(7<<8));

    child->pid=51;child->parent_pid=50;child->state=TASK_EXITED;
    child->flags=TASK_FLAG_WAITABLE_CHILD|TASK_FLAG_RESOURCES_RELEASED;
    child->uid = 1002;
    struct linux_siginfo info={0};swapped=(uintptr_t)&info;contended=true;
    assert(syscall_legacy_process(LINUX_SYS_WAITID,1,51,(uintptr_t)&info,4|0x01000000u,0,0)==KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(child->pid==51);contended=false;
    assert(!syscall_legacy_process(LINUX_SYS_WAITID,1,51,(uintptr_t)&info,4|0x01000000u,0,0));
    assert(child->pid==51 && info.fields.child.pid==51 && info.fields.child.uid==42);
    assert(!syscall_legacy_process(LINUX_SYS_WAITID,1,51,(uintptr_t)&info,4,0,0));
    assert(child->pid==0 && info.fields.child.status==7 && info.fields.child.uid==42);

    child->pid=51;child->parent_pid=50;child->state=TASK_READY;
    child->flags=TASK_FLAG_WAITABLE_CHILD;status=123;swapped=(uintptr_t)&status;contended=true;
    unsigned old=prepares;
    assert(!syscall_legacy_process(LINUX_SYS_WAIT4,51,(uintptr_t)&status,1,0,0,0));
    assert(prepares==old && status==123);
    memset(&info,0x5a,sizeof(info));swapped=(uintptr_t)&info;
    assert(syscall_legacy_process(LINUX_SYS_WAITID,1,51,(uintptr_t)&info,4|1,0,0)==KERNEL_SYSCALL_SWAP_CONTENDED);
    contended=false;
    assert(!syscall_legacy_process(LINUX_SYS_WAITID,1,51,(uintptr_t)&info,4|1,0,0));
    assert(!info.signo && !info.fields.child.pid && !info.fields.child.uid);

    /* A sibling may consume the unreserved event while the first waiter is
     * parked. Its retry must observe ECHILD, never a fabricated old result. */
    child->pid=51;child->parent_pid=50;child->state=TASK_EXITED;
    child->flags=TASK_FLAG_WAITABLE_CHILD|TASK_FLAG_RESOURCES_RELEASED;
    status=-1;swapped=(uintptr_t)&status;contended=true;
    assert(syscall_legacy_process(LINUX_SYS_WAIT4,51,(uintptr_t)&status,0,0,0,0)==KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(child->pid==51 && status==-1);
    int peer_status=-1;current_pid[0]=52;swapped=0;contended=false;
    assert(syscall_legacy_process(LINUX_SYS_WAIT4,51,(uintptr_t)&peer_status,0,0,0,0)==51);
    assert(peer_status==(7<<8) && !child->pid);
    current_pid[0]=50;
    assert(syscall_legacy_process(LINUX_SYS_WAIT4,51,(uintptr_t)&status,0,0,0,0)==-RELIEFOS_ECHILD);
    assert(status==-1);

    /* STOP and CONT notifications also remain queued on prerequisite wait;
     * WNOWAIT observes the event without clearing the scheduler's flag. */
    child->pid=51;child->parent_pid=50;child->state=TASK_STOPPED;
    child->flags=TASK_FLAG_WAITABLE_CHILD;child->child_event=TASK_CHILD_EVENT_STOPPED;
    child->stop_signal=19;memset(&info,0,sizeof(info));
    child->uid = 9000;
    swapped=(uintptr_t)&info;contended=true;
    assert(syscall_legacy_process(LINUX_SYS_WAITID,1,51,(uintptr_t)&info,2|0x01000000u,0,0)==KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(child->child_event==TASK_CHILD_EVENT_STOPPED);
    contended=false;
    assert(!syscall_legacy_process(LINUX_SYS_WAITID,1,51,(uintptr_t)&info,2|0x01000000u,0,0));
    assert(info.code==5 && info.fields.child.status==19 && child->child_event==TASK_CHILD_EVENT_STOPPED);
    assert(info.fields.child.uid == 65534 && child->uid == 9000);
    assert(!syscall_legacy_process(LINUX_SYS_WAITID,1,51,(uintptr_t)&info,2,0,0));
    assert(child->child_event==TASK_CHILD_EVENT_NONE);
    child->state=TASK_READY;child->child_event=TASK_CHILD_EVENT_CONTINUED;
    child->uid = 1002;
    swapped=(uintptr_t)&info;contended=true;
    assert(syscall_legacy_process(LINUX_SYS_WAITID,1,51,(uintptr_t)&info,8,0,0)==KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(child->child_event==TASK_CHILD_EVENT_CONTINUED);contended=false;
    assert(!syscall_legacy_process(LINUX_SYS_WAITID,1,51,(uintptr_t)&info,8,0,0));
    assert(info.code==6 && info.fields.child.status==18 && child->child_event==TASK_CHILD_EVENT_NONE);
    assert(info.fields.child.uid == 42);

    child->state=TASK_READY;

    /* Deferred robust cleanup prevents observation and reaping before output. */
    child->state=TASK_EXITED;child->flags=TASK_FLAG_WAITABLE_CHILD;
    cleanup_result=SWAP_STORAGE_CONTENDED;swapped=(uintptr_t)&status;contended=true;old=prepares;
    assert(syscall_legacy_process(LINUX_SYS_WAIT4,51,(uintptr_t)&status,0,0,0,0)==-RELIEFOS_EAGAIN);
    assert(child->pid==51 && prepares==old && !(child->flags&TASK_FLAG_REAP_IN_PROGRESS));
    swapped=0;memset(&info,0x5a,sizeof(info));
    assert(!syscall_legacy_process(LINUX_SYS_WAITID,1,51,(uintptr_t)&info,4|1,0,0));
    assert(!info.signo && !info.fields.child.pid && child->pid==51);
    cleanup_result=1;contended=false;
    assert(syscall_legacy_process(LINUX_SYS_WAIT4,51,(uintptr_t)&status,0,0,0,0)==51);
    assert(!child->pid && status==(7<<8));

    /* A permanently invalid output keeps the inherited late-EFAULT order. */
    child->pid=51;child->parent_pid=50;child->state=TASK_EXITED;
    child->flags=TASK_FLAG_WAITABLE_CHILD|TASK_FLAG_RESOURCES_RELEASED;
    invalid=(uintptr_t)&status;swapped=0;
    assert(syscall_legacy_process(LINUX_SYS_WAIT4,51,(uintptr_t)&status,0,0,0,0)==-RELIEFOS_EFAULT);
    assert(!child->pid);
    memset(&info,0x5a,sizeof(info));invalid=(uintptr_t)&info;
    assert(syscall_legacy_process(LINUX_SYS_WAITID,1,51,(uintptr_t)&info,4,0,0)==-RELIEFOS_EFAULT);
    invalid=0;
    assert(syscall_legacy_process(LINUX_SYS_WAITID,1,51,(uintptr_t)&info,4,0,0)==-RELIEFOS_ECHILD);
    assert(!info.signo && !info.fields.child.pid);
    check_pidfd_wait_swap(child);
    user_namespace_put(parent->user_ns);
    parent->user_ns = NULL;
    execution_lock_depth=0;interrupts_enabled=true;free(parent);free(child);free(peer);
    puts("PASS wait4/waitid readiness, pidfd and numeric swap retry, cleanup gate and late errors");return 0;
}

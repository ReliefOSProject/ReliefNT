/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../kernel/syscall/process/process.c"

static struct task caller, target, hidden;
static unsigned updates;
void *kernel_malloc(size_t size) { return malloc(size); }
void kernel_free(void *buffer) { free(buffer); }

struct task *sched_current_task(void) { return &caller; }
struct task *sched_find(uint32_t pid)
{
    return pid == caller.pid ? &caller : pid == target.pid ? &target :
        pid == hidden.pid ? &hidden : NULL;
}
uint32_t sched_current_pid(void) { return caller.pid; }
struct task *sched_task_at(uint32_t index)
{
    struct task *const tasks[] = {&caller,&target,&hidden};
    return index < 3 ? tasks[index] : NULL;
}
int sched_task_priority_set(uint32_t pid, int priority, const struct task *requester,
                            int *applied_priority)
{
    assert(requester == &caller);
    struct task *task = sched_find(pid);
    if (!task || task->kind != TASK_KIND_USER || task->state == TASK_EXITED)
        return -LINUX_ESRCH;
    if (priority < -20) priority = -20;
    if (priority > 19) priority = 19;
    if (priority < task->priority && !task_ns_capable(requester, NULL, CAP_SYS_NICE) &&
        (uint64_t)(20 - priority) > sched_task_limits(task)->nice.rlim_cur)
        return -LINUX_EACCES;
    task->priority = priority;
    ++updates;
    if (applied_priority) *applied_priority = priority;
    return 0;
}

int main(void)
{
    caller = (struct task){.pid=41, .kind=TASK_KIND_USER, .state=TASK_READY,
        .uid=1000, .euid=1000, .priority=-10};
    target = (struct task){.pid=42, .tgid=40, .kind=TASK_KIND_USER, .state=TASK_READY,
        .uid=1000, .euid=1000, .priority=-10};
    /* The renice child may lower the priority of its same-owner parent. */
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,42,0,0)==0);
    assert(target.priority==0 && updates==1);
    assert(syscall_process_control(LINUX_SYS_GETPRIORITY,0,42,0,0)==20);
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,42,-1,0)==-LINUX_EACCES);
    assert(target.priority==0 && updates==1);
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,0,0,0)==0);
    assert(caller.priority==0);
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,0,-1,0)==-LINUX_EACCES);
    target.uid=target.euid=2000;
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,42,10,0)==-LINUX_EPERM);
    assert(syscall_process_control(LINUX_SYS_GETPRIORITY,0,42,0,0)==20);
    /* Modern Linux accepts a match with either target real/effective uid. */
    target.euid=1000;
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,42,1,0)==0);
    target.euid=2000;target.uid=1000;
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,42,2,0)==0);
    target.limits.nice.rlim_cur=20;
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,42,0,0)==0);
    assert(target.priority==0);
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,42,-1,0)==-LINUX_EACCES);
    caller.uid=1000;caller.euid=3000;
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,42,3,0)==-LINUX_EPERM);
    caller.uid=caller.euid=0;
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,42,3,0)==-LINUX_EPERM);
    _Static_assert(CAP_SYS_NICE == 23, "Linux capability number");
    caller.cap_effective=1ULL<<CAP_SYS_NICE;
    assert(task_ns_capable(&caller, target.user_ns, CAP_SYS_NICE));
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,42,-99,0)==0);
    assert(target.priority==-20);
    assert(syscall_process_control(LINUX_SYS_GETPRIORITY,0,42,0,0)==40);
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,42,99,0)==0);
    assert(target.priority==19);
    target.priority=-1;
    assert(syscall_process_control(LINUX_SYS_GETPRIORITY,0,42,0,0)==21);
    assert(syscall_process_control(LINUX_SYS_GETPRIORITY,0,99,0,0)==-LINUX_ESRCH);
    target.state=TASK_EXITED;
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,0,42,0,0)==-LINUX_ESRCH);
    puts("PASS PRIO_PROCESS: same-owner lowering, capability/raise checks, clamp, Linux encoding and ESRCH");

    struct pid_namespace pid_ns={0};
    struct user_namespace *user_ns;
    struct user_namespace_file uid_map;
    const char map[]="10 1000 1";
    uint32_t written;
    caller.uid=caller.euid=1000;
    caller.cap_effective=0;
    assert(!user_namespace_create(&caller,&user_ns));
    assert(!user_namespace_file_open(user_ns,&caller,USER_NAMESPACE_UID_MAP,true,&uid_map));
    assert(!user_namespace_file_write(&uid_map,&caller,0,map,sizeof(map)-1,&written));
    assert(written==sizeof(map)-1);
    user_namespace_file_close(&uid_map);
    caller = (struct task){.pid=41,.process_group=41,.kind=TASK_KIND_USER,.state=TASK_READY,
        .uid=1000,.euid=1000,.priority=0,.pid_ns=&pid_ns,.user_ns=user_ns,.pid_map_count=1,
        .pid_numbers={{.namespace=&pid_ns,.tid=1,.tgid=1}}};
    target = (struct task){.pid=42,.process_group=41,.kind=TASK_KIND_USER,.state=TASK_READY,
        .uid=1000,.euid=1000,.priority=3,.pid_ns=&pid_ns,.user_ns=user_ns,.pid_map_count=1,
        .pid_numbers={{.namespace=&pid_ns,.tid=2,.tgid=2}}};
    hidden = (struct task){.pid=43,.process_group=41,.kind=TASK_KIND_USER,.state=TASK_READY,
        .uid=1000,.euid=1000,.priority=-9};
    assert(syscall_process_control(LINUX_SYS_GETPRIORITY,LINUX_PRIO_PGRP,0,0,0)==20);
    assert(syscall_process_control(LINUX_SYS_GETPRIORITY,LINUX_PRIO_PGRP,1,0,0)==20);
    assert(syscall_process_control(LINUX_SYS_GETPRIORITY,LINUX_PRIO_USER,10,0,0)==20);
    assert(syscall_process_control(LINUX_SYS_GETPRIORITY,LINUX_PRIO_USER,0,0,0)==20);
    assert(syscall_process_control(LINUX_SYS_GETPRIORITY,LINUX_PRIO_USER,11,0,0)==-LINUX_ESRCH);
    assert(syscall_process_control(LINUX_SYS_GETPRIORITY,LINUX_PRIO_PGRP,41,0,0)==-LINUX_ESRCH);
    target.uid=target.euid=2000;
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,LINUX_PRIO_PGRP,1,5,0)==-LINUX_EPERM);
    assert(caller.priority==5 && target.priority==3 && hidden.priority==-9);
    target.uid=target.euid=1000;
    assert(syscall_process_control(LINUX_SYS_SETPRIORITY,LINUX_PRIO_USER,10,7,0)==0);
    assert(caller.priority==7 && target.priority==7 && hidden.priority==-9);
    assert(syscall_process_control(LINUX_SYS_GETPRIORITY,LINUX_PRIO_PGRP,0,0,0)==13);
    user_namespace_put(user_ns);
    puts("PASS PRIO_PGRP and PRIO_USER: namespace IDs, best priority, partial updates and ESRCH");
    return 0;
}

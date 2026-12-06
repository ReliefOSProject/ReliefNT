#include <assert.h>
#include <stdio.h>
#include "../../kernel/syscall/process/process.c"
#include <reliefnt/file_limits.h>

static struct task caller, target;
static uint64_t readonly;
static unsigned file_signals;
/** @brief Count the file-size signal without modifying fixture task state.
 * @param task Expected caller. @param signal_number Required SIGXFSZ.
 * @return Zero after recording the delivery.
 */
int kernel_signal_queue_task(struct task *task, int signal_number)
{ assert(task == &caller && signal_number == 25); ++file_signals; return 0; }
struct task *sched_current_task(void) { return &caller; }
struct task *sched_find(uint32_t pid) { return pid == 7 ? &target : NULL; }
struct task *pid_namespace_find_task(const struct pid_namespace *ns, uint32_t pid,
                                     bool include_threads)
{ (void)ns; (void)include_threads; return sched_find(pid); }
bool user_range_ok(uint64_t address, uint64_t length)
{ return address >= 4096 && address + length >= address; }
bool user_range_writable(uint64_t address, uint64_t length)
{ return user_range_ok(address, length) && address != readonly; }

/**
 * @brief Exercise the complete getrlimit probe used by the stock PAM stack.
 * @note Unavailable limits are skipped on EINVAL; they must not appear
 * supported or make an otherwise usable prlimit64 syscall look unavailable.
 */
static void test_limit_discovery(void)
{
    const uint32_t unavailable = (1u << LINUX_RLIMIT_CPU) | (1u << LINUX_RLIMIT_RSS) |
        (1u << LINUX_RLIMIT_LOCKS) | (1u << LINUX_RLIMIT_MSGQUEUE) |
        (1u << LINUX_RLIMIT_NICE) | (1u << LINUX_RLIMIT_RTTIME);
    for (uint32_t resource = 0; resource < LINUX_RLIM_NLIMITS; ++resource) {
        const bool missing = (unavailable & (1u << resource)) != 0;
        const struct linux_rlimit64 finite = {1, 2};
        struct linux_rlimit64 out = {UINT64_MAX, UINT64_MAX};
        int expected = missing ? -LINUX_EINVAL : 0;
        assert(process_resource_limit(LINUX_SYS_PRLIMIT64, 0, resource, 0,
                                      (uintptr_t)&out) == expected);
        assert(process_resource_limit(LINUX_SYS_GETRLIMIT, resource,
                                      (uintptr_t)&out, 0, 0) == expected);
        if (missing) {
            assert(out.rlim_cur == UINT64_MAX && out.rlim_max == UINT64_MAX);
            assert(process_resource_limit(LINUX_SYS_SETRLIMIT, resource,
                                          (uintptr_t)&finite, 0, 0) == -LINUX_EINVAL);
        } else {
            assert(out.rlim_cur == 0 && out.rlim_max == 0);
        }
    }
    puts("PASS PAM resource discovery: implemented values and distinct unavailable limits");
}

int main(void)
{
    test_limit_discovery();
    struct task_address_space_state shared = {0};
    caller.shared_mm = &shared;
    caller.euid = caller.fsuid = 1000;
    caller.egid = caller.fsgid = 100;
    caller.cap_permitted = 3;
    task_credentials_prepare(&caller, 1000, 100, 1000, 100, 1);
    assert(!shared.nondumpable);
    task_credentials_prepare(&caller, 1000, 100, 1001, 100, 3);
    assert(shared.nondumpable && !caller.address_space.nondumpable);
    shared.nondumpable = false;
    task_credentials_prepare(&caller, 1000, 100, 1000, 100, 7);
    assert(shared.nondumpable);
    caller = (struct task){0};
    /* systemd RestrictRealtime queries and sets the process-wide RTPRIO limit. */
    struct linux_rlimit64 realtime = {0, 0}, realtime_old;
    assert(process_resource_limit(LINUX_SYS_GETRLIMIT, LINUX_RLIMIT_RTPRIO,
        (uintptr_t)&realtime_old, 0, 0) == 0);
    assert(realtime_old.rlim_cur == 0 && realtime_old.rlim_max == 0);
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, 0, LINUX_RLIMIT_RTPRIO,
        (uintptr_t)&realtime, 0) == 0);
    realtime = (struct linux_rlimit64){20, 40};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_RTPRIO,
        (uintptr_t)&realtime, 0, 0) == -LINUX_EPERM);
    caller.cap_effective = 1ULL << CAP_SYS_RESOURCE;
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_RTPRIO,
        (uintptr_t)&realtime, 0, 0) == 0);
    caller.cap_effective = 0;
    target = caller;
    target.shared_limits = &caller.limits;
    realtime = (struct linux_rlimit64){15, 40};
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, 7, LINUX_RLIMIT_RTPRIO,
        (uintptr_t)&realtime, (uintptr_t)&realtime_old) == 0);
    assert(realtime_old.rlim_cur == 20 && realtime_old.rlim_max == 40);
    assert(process_resource_limit(LINUX_SYS_GETRLIMIT, LINUX_RLIMIT_RTPRIO,
        (uintptr_t)&realtime_old, 0, 0) == 0);
    assert(realtime_old.rlim_cur == 15 && realtime_old.rlim_max == 40);
    realtime = (struct linux_rlimit64){41, 40};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_RTPRIO,
        (uintptr_t)&realtime, 0, 0) == -LINUX_EINVAL);
    realtime = (struct linux_rlimit64){16, 41};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_RTPRIO,
        (uintptr_t)&realtime, 0, 0) == -LINUX_EPERM);
    target.limits = *sched_task_limits(&caller);
    target.shared_limits = NULL;
    realtime = (struct linux_rlimit64){0, 0};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_RTPRIO,
        (uintptr_t)&realtime, 0, 0) == 0);
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, 7, LINUX_RLIMIT_RTPRIO,
        0, (uintptr_t)&realtime_old) == 0);
    assert(realtime_old.rlim_cur == 15 && realtime_old.rlim_max == 40);
    caller = (struct task){0};
    target = (struct task){0};
    struct linux_rlimit64 core = {0, 0}, core_old;
    assert(process_resource_limit(LINUX_SYS_GETRLIMIT, LINUX_RLIMIT_CORE,
        (uintptr_t)&core_old, 0, 0) == 0);
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_CORE,
        (uintptr_t)&core, 0, 0) == 0);
    core.rlim_max = 1;
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_CORE,
        (uintptr_t)&core, 0, 0) == -LINUX_EPERM);
    caller.cap_effective = 1ULL << CAP_SYS_RESOURCE;
    core = (struct linux_rlimit64){4096, LINUX_RLIM_INFINITY};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_CORE,
        (uintptr_t)&core, 0, 0) == 0);
    target = caller;
    target.shared_limits = &caller.limits;
    core = (struct linux_rlimit64){2048, 4096};
    readonly = (uintptr_t)&core_old;
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, 7, LINUX_RLIMIT_CORE,
        (uintptr_t)&core, readonly) == -LINUX_EFAULT);
    readonly = 0;
    assert(process_resource_limit(LINUX_SYS_GETRLIMIT, LINUX_RLIMIT_CORE,
        (uintptr_t)&core_old, 0, 0) == 0);
    assert(core_old.rlim_cur == 2048 && core_old.rlim_max == 4096);
    core = (struct linux_rlimit64){4097, 4096};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_CORE,
        (uintptr_t)&core, 0, 0) == -LINUX_EINVAL);
    caller.cap_effective = 0;
    struct linux_rlimit64 initial_nproc;
    assert(process_resource_limit(LINUX_SYS_GETRLIMIT, LINUX_RLIMIT_NPROC,
        (uintptr_t)&initial_nproc, 0, 0) == 0);
    caller.limits.nproc = (struct linux_rlimit64){2, 4};
    initial_nproc = (struct linux_rlimit64){1, 4};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_NPROC,
        (uintptr_t)&initial_nproc, 0, 0) == 0 && caller.limits.nproc.rlim_cur == 1);
    initial_nproc.rlim_max = 5;
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_NPROC,
        (uintptr_t)&initial_nproc, 0, 0) == -LINUX_EPERM);
    caller.limits.nofile = (struct linux_rlimit64){1024,1048576};
    target = caller;
    target.shared_limits = &caller.limits;
    struct linux_rlimit64 value = {128,256}, old;
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, 7, 7, (uintptr_t)&value, (uintptr_t)&old) == 0);
    assert(old.rlim_cur == 1024 && old.rlim_max == 1048576);
    assert(caller.limits.nofile.rlim_cur == 128 && caller.limits.nofile.rlim_max == 256);
    value = (struct linux_rlimit64){64,256};
    readonly = (uintptr_t)&old;
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, 7, 7, (uintptr_t)&value, readonly) == -LINUX_EFAULT);
    assert(caller.limits.nofile.rlim_cur == 64);
    readonly = 0;
    value = (struct linux_rlimit64){32,256};
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, 0x100000007ULL, 0x100000007ULL,
                                  (uintptr_t)&value, (uintptr_t)&value) == 0);
    assert(value.rlim_cur == 64 && caller.limits.nofile.rlim_cur == 32);
    caller.uid = caller.euid = caller.suid = target.uid = target.euid = target.suid = 1000;
    caller.gid = caller.egid = caller.sgid = target.gid = target.egid = target.sgid = 2000;
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, 7, 7, 0, (uintptr_t)&old) == 0);
    ++target.sgid;
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, 7, 7, 0, (uintptr_t)&old) == -LINUX_EPERM);
    value = (struct linux_rlimit64){32,257};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, 7, (uintptr_t)&value, 0, 0) == -LINUX_EPERM);
    value = (struct linux_rlimit64){257,256};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, 7, (uintptr_t)&value, 0, 0) == -LINUX_EINVAL);
    assert(process_resource_limit(LINUX_SYS_GETRLIMIT, 16, 1, 0, 0) == -LINUX_EINVAL);
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, 16, 1, 0, 0) == -LINUX_EFAULT);
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, -1, 16, 0, 1) == -LINUX_ESRCH);
    --target.sgid;
    caller.limits.sigpending = (struct linux_rlimit64){128, 256};
    value = (struct linux_rlimit64){0, 256};
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, 7, LINUX_RLIMIT_SIGPENDING,
        (uintptr_t)&value, (uintptr_t)&old) == 0);
    assert(old.rlim_cur == 128 && caller.limits.sigpending.rlim_cur == 0);
    value = (struct linux_rlimit64){128, 256};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_SIGPENDING,
        (uintptr_t)&value, 0, 0) == 0);
    value.rlim_max = 257;
    caller.euid = 0; /* A numeric root UID alone does not grant CAP_SYS_RESOURCE. */
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_SIGPENDING,
        (uintptr_t)&value, 0, 0) == -LINUX_EPERM);
    caller.cap_effective = 1ULL << CAP_SYS_RESOURCE;
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_SIGPENDING,
        (uintptr_t)&value, 0, 0) == 0);

    /* RLIMIT_STACK is a real process-wide limit, not a fixed query result. */
    caller.limits.stack = (struct linux_rlimit64){8192ULL * 1024ULL, LINUX_RLIM_INFINITY};
    value = (struct linux_rlimit64){4096ULL * 1024ULL, LINUX_RLIM_INFINITY};
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, 7, LINUX_RLIMIT_STACK,
        (uintptr_t)&value, (uintptr_t)&old) == 0);
    assert(old.rlim_cur == 8192ULL * 1024ULL && old.rlim_max == LINUX_RLIM_INFINITY);
    assert(caller.limits.stack.rlim_cur == 4096ULL * 1024ULL);
    assert(process_resource_limit(LINUX_SYS_GETRLIMIT, LINUX_RLIMIT_STACK,
        (uintptr_t)&old, 0, 0) == 0 && old.rlim_cur == 4096ULL * 1024ULL);
    value = (struct linux_rlimit64){2048ULL * 1024ULL, 1024ULL * 1024ULL};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_STACK,
        (uintptr_t)&value, 0, 0) == -LINUX_EINVAL);
    caller.cap_effective = 0;
    value = (struct linux_rlimit64){1024ULL * 1024ULL, LINUX_RLIM_INFINITY};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_STACK,
        (uintptr_t)&value, 0, 0) == 0);
    value = (struct linux_rlimit64){512ULL * 1024ULL, 512ULL * 1024ULL};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_STACK,
        (uintptr_t)&value, 0, 0) == 0);
    caller.cap_effective = 1ULL << CAP_SYS_RESOURCE;
    value = (struct linux_rlimit64){768ULL * 1024ULL, 768ULL * 1024ULL};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_STACK,
        (uintptr_t)&value, 0, 0) == 0);
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, -1, LINUX_RLIMIT_STACK, 0, 1) == -LINUX_ESRCH);
    assert(process_resource_limit(LINUX_SYS_GETRLIMIT, -1, 1, 0, 0) == -LINUX_EINVAL);
    caller.cap_effective = 0;
    caller.limits.memlock = (struct linux_rlimit64){65536, 65536};
    value = (struct linux_rlimit64){4096, 65536};
    assert(process_resource_limit(LINUX_SYS_PRLIMIT64, 7, LINUX_RLIMIT_MEMLOCK,
        (uintptr_t)&value, (uintptr_t)&old) == 0);
    assert(old.rlim_cur == 65536 && target.shared_limits->memlock.rlim_cur == 4096);
    value.rlim_max = 65537;
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_MEMLOCK,
        (uintptr_t)&value, 0, 0) == -LINUX_EPERM);
    value = (struct linux_rlimit64){0, 65536};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT, LINUX_RLIMIT_MEMLOCK,
        (uintptr_t)&value, 0, 0) == 0 && !target.shared_limits->memlock.rlim_cur);
    caller.cap_effective=1ULL<<CAP_SYS_RESOURCE;
    caller.limits.fsize=(struct linux_rlimit64){LINUX_RLIM_INFINITY,LINUX_RLIM_INFINITY};
    value=(struct linux_rlimit64){8,16};
    assert(!process_resource_limit(LINUX_SYS_PRLIMIT64,7,LINUX_RLIMIT_FSIZE,
                                  (uintptr_t)&value,(uintptr_t)&old));
    assert(old.rlim_cur==LINUX_RLIM_INFINITY && caller.limits.fsize.rlim_cur==8);
    uint64_t count=10;
    assert(!task_file_limit_write(&caller,5,&count,true) && count==3 && !file_signals);
    count=1;
    assert(task_file_limit_write(&caller,8,&count,true)==-LINUX_EFBIG && file_signals==1);
    assert(task_file_limit_write(&caller,8,&count,false)==-LINUX_EFBIG && file_signals==1);
    count=0;
    assert(!task_file_limit_write(&caller,100,&count,true) && file_signals==1);
    assert(!task_file_limit_size(&caller,8));
    assert(task_file_limit_size(&caller,9)==-LINUX_EFBIG && file_signals==2);
    value=(struct linux_rlimit64){0,0};
    assert(!process_resource_limit(LINUX_SYS_SETRLIMIT,LINUX_RLIMIT_FSIZE,(uintptr_t)&value,0,0));
    assert(!process_resource_limit(LINUX_SYS_GETRLIMIT,LINUX_RLIMIT_FSIZE,(uintptr_t)&old,0,0));
    assert(!old.rlim_cur && !old.rlim_max);
    caller.cap_effective=0;value=(struct linux_rlimit64){1,1};
    assert(process_resource_limit(LINUX_SYS_SETRLIMIT,LINUX_RLIMIT_FSIZE,(uintptr_t)&value,0,0)==-LINUX_EPERM);
    puts("PASS native rlimits, including shared FSIZE state, short writes, SIGXFSZ and OpenSSH's zero limit");
}

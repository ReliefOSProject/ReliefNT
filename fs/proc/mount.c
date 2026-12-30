/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/pseudo_fs.h>
#include <reliefnt/permissions.h>
#include <reliefnt/sched.h>
#include <linux/pid_namespace.h>
#include <reliefnt/syscall_internal.h>
#include <linux/errno.h>
#include <linux/mount.h>
#include <linux/slab.h>

struct proc_mount_policy {
    uint32_t gid;
    bool invisible;
    struct pid_namespace *pid_ns;
};

static void proc_instance_get(void *value)
{
    struct proc_mount_policy *policy = value;
    policy->pid_ns = get_pid_ns(policy->pid_ns);
}

static void proc_instance_put(void *value)
{
    struct proc_mount_policy *policy = value;
    put_pid_ns(policy->pid_ns);
}

static int proc_lookup_instance(void *value,const char *name,struct storage_node *node)
{ return proc_lookup_ns(name,node,((struct proc_mount_policy *)value)->pid_ns); }
static int proc_read_instance(void *value,const char *name,uint64_t offset,void *buffer,
                              uint32_t capacity,uint32_t *read)
{ return proc_read_ns(name,offset,buffer,capacity,read,((struct proc_mount_policy *)value)->pid_ns); }
static int proc_write_instance(void *value,const char *name,uint64_t offset,const void *buffer,
                               uint32_t length,uint32_t *written)
{ return proc_control_write_ns(name,offset,buffer,length,written,
                               ((struct proc_mount_policy *)value)->pid_ns); }
static int proc_truncate_instance(void *value,const char *name,uint64_t length)
{ return proc_control_truncate_ns(name,length,((struct proc_mount_policy *)value)->pid_ns); }
static bool proc_immediate_instance(void *value,const char *name)
{ return proc_control_immediate_ns(name,((struct proc_mount_policy *)value)->pid_ns); }
static int proc_readdir_instance(void *value,const char *name,uint64_t *cursor,
                                 struct reliefos_dir_entry *entry)
{ return proc_readdir_ns(name,cursor,entry,((struct proc_mount_policy *)value)->pid_ns); }
static int proc_readlink_instance(void *value,const char *name,char *buffer,uint32_t capacity)
{ return proc_readlink_ns(name,buffer,capacity,((struct proc_mount_policy *)value)->pid_ns); }
static int proc_identity_instance(void *value, const char *name, void **identity, bool *magic)
{
    struct proc_mount_policy *policy = value;
    struct pid *pid = NULL;
    *identity = NULL;
    *magic = false;
    struct proc_dir_entry *de = proc_lookup_de(name);
    if (!de) {
        int rc = policy ? proc_mount_node_identity_ns(name, &pid, magic, policy->pid_ns) :
                          proc_mount_node_identity(name, &pid, magic);
        if (rc || !pid) return rc;
    }
    struct proc_inode *ei = kzalloc(sizeof(*ei), GFP_KERNEL);
    if (!ei) {
        if (pid) sched_task_identity_put(pid);
        pde_put(de);
        return -ENOMEM;
    }
    if (de) proc_get_inode(ei, de);
    ei->pid = pid;
    *identity = ei;
    return 0;
}

static int proc_follow_instance(void *value,const char *name,struct path *out)
{ return proc_mount_magic_target_ns(name,out,((struct proc_mount_policy *)value)->pid_ns); }
static int proc_stat_link_instance(void *value,const char *name,struct kstat *out)
{ return proc_mount_magic_stat_ns(name,out,((struct proc_mount_policy *)value)->pid_ns); }
static int proc_permissions_instance(void *value,const char *name,const struct storage_node *node,
                                     struct reliefos_permissions *mode,bool write)
{ return proc_control_permissions_ns(name,node,mode,write,
                                     ((struct proc_mount_policy *)value)->pid_ns); }
static int proc_access_instance(void *value,const char *name,const struct task_struct *task,
                                uint32_t access)
{ (void)value; return proc_control_access(name,task,access); }
static int proc_open_instance(void *value,const char *name,uint32_t flags,void **state)
{ return proc_file_open_ns(name,flags,state,((struct proc_mount_policy *)value)->pid_ns); }
static void proc_getattr_instance(void *value,const char *name,struct kstat *out)
{ proc_getattr_ns(name,out,((struct proc_mount_policy *)value)->pid_ns); }

/** @brief Compare one comma-delimited option field to a literal.
 * @param start First byte. @param length Field length. @param value Literal.
 * @return True when the entire field matches.
 */
static bool proc_option_equal(const char *start,size_t length,const char *value)
{
    return __builtin_strlen(value)==length && !__builtin_memcmp(start,value,length);
}

/** @brief Parse supported proc options into a temporary policy.
 * @param options Comma-separated options or NULL. @param policy In/out policy.
 * @return Zero or EINVAL; caller publishes the candidate only after success.
 */
static int proc_parse_options(const char *options,struct proc_mount_policy *policy)
{
    const char *item=options;
    while(item && *item) {
        while(*item==',')++item;
        if(!*item)break;
        const char *end=item;
        while(*end && *end!=',')++end;
        const char *equals=item;
        while(equals<end && *equals!='=')++equals;
        if(equals==end)return -EINVAL;
        const char *value=equals+1;
        size_t key_length=(size_t)(equals-item),value_length=(size_t)(end-value);
        if(proc_option_equal(item,key_length,"hidepid")) {
            if(proc_option_equal(value,value_length,"off") || proc_option_equal(value,value_length,"0"))
                policy->invisible=false;
            else if(proc_option_equal(value,value_length,"invisible") || proc_option_equal(value,value_length,"2"))
                policy->invisible=true;
            else return -EINVAL;
        } else if(proc_option_equal(item,key_length,"gid")) {
            if(!value_length)return -EINVAL;
            uint32_t gid=0;
            for(const char *p=value;p<end;++p) {
                if(*p<'0' || *p>'9')return -EINVAL;
                uint32_t digit=(uint32_t)(*p-'0');
                if(gid>(UINT32_MAX-digit)/10)return -EINVAL;
                gid=gid*10+digit;
            }
            if(gid==UINT32_MAX)return -EINVAL;
            policy->gid=gid;
        } else return -EINVAL;
        item=end;
    }
    return 0;
}

/** @copydoc proc_validate_mount_options */
int proc_validate_mount_options(const char *options)
{
    struct proc_mount_policy policy={0};
    return proc_parse_options(options,&policy);
}

/** @brief Apply the proc visibility rule to one live target task.
 * @param policy Borrowed instance policy. @param target Borrowed live task.
 * @return True when the current caller may observe the target.
 */
static bool proc_task_visible(const struct proc_mount_policy *policy,struct task_struct *target)
{
    if(!policy->invisible || !target)return true;
    struct task_struct *caller=sched_current_task();
    return task_in_group(caller,policy->gid,false) || proc_stat_mm_visible(caller,target);
}

/** @brief Check an intrinsic proc key against its instance and live identity.
 * @param instance Borrowed proc policy. @param name Intrinsic key.
 * @param identity Optional pinned PID identity. @return Zero or ENOENT.
 */
static int proc_key_authorize(void *instance,const char *name,void *identity)
{
    const char *leaf=NULL;
    struct proc_mount_policy *policy=instance;
    struct proc_inode *ei = identity;
    if (ei && ei->pde) return READ_ONCE(ei->pde->removed) ? -ENOENT : 0;
    struct task_struct *task=ei ? sched_task_identity_task(ei->pid) :
        proc_view_task(name,&leaf,policy->pid_ns);
    return proc_task_visible(instance,task) ? 0 : -ENOENT;
}

/** @brief Filter process and thread names from instance-specific enumeration.
 * @param instance Borrowed proc policy. @param directory Intrinsic directory.
 * @param name Candidate entry. @return True when the entry is visible.
 */
static bool proc_entry_visible(void *instance,const char *directory,const char *name)
{
    struct proc_mount_policy *policy=instance;
    const struct pid_namespace *pid_ns=policy->pid_ns;
    const char *leaf=NULL;
    if(__builtin_strcmp(directory,"/proc") &&
       (!proc_view_task(directory,&leaf,pid_ns) || !leaf || __builtin_strcmp(leaf,"task")))return true;
    if(*name<'0' || *name>'9')return true;
    uint32_t pid=0;
    for(const char *p=name;*p;++p) {
        if(*p<'0' || *p>'9')return true;
        uint32_t digit=(uint32_t)(*p-'0');
        if(pid>(UINT32_MAX-digit)/10)return false;
        pid=pid*10+digit;
    }
    struct task_struct *parent=__builtin_strcmp(directory,"/proc") ?
        proc_view_task(directory,&leaf,pid_ns) : NULL;
    bool thread_directory=parent && leaf && !__builtin_strcmp(leaf,"task");
    struct task_struct *task=pid_namespace_find_task(pid_ns,pid,thread_directory);
    if(thread_directory && task && sched_task_tgid(task)!=sched_task_tgid(parent))return false;
    return task && proc_task_visible(instance,task);
}

/** @brief Atomically update explicitly supplied proc instance options.
 * @param instance Borrowed live policy. @param flags Already validated flags.
 * @param options Comma-separated changes. @return Zero or EINVAL.
 */
static int proc_reconfigure(void *instance,uint64_t flags,const char *options)
{
    (void)flags;
    struct proc_mount_policy *policy=instance,candidate=*policy;
    int rc=proc_parse_options(options,&candidate);
    if(!rc)*policy=candidate;
    return rc;
}

static int proc_key_identity(const char *name, void **out, bool *magic)
{
    return proc_identity_instance(NULL, name, out, magic);
}

static bool proc_key_alive(void *identity)
{
    struct proc_inode *ei = identity;
    return ei->pde ? !READ_ONCE(ei->pde->removed) : sched_task_identity_task(ei->pid) != NULL;
}

static bool proc_same_identity(void *left, void *right)
{
    struct proc_inode *a = left, *b = right;
    return a->pid == b->pid && a->pde == b->pde;
}

static struct inode *proc_key_inode(void *identity)
{
    struct proc_inode *ei = identity;
    return ei->pde ? &ei->vfs_inode : NULL;
}

static void proc_key_put(void *identity)
{
    struct proc_inode *ei = identity;
    if (ei->pid) sched_task_identity_put(ei->pid);
    pde_put(ei->pde);
    kfree(ei);
}

/** @copydoc proc_create_vfs_mount_in_namespace */
int proc_create_vfs_mount_in_namespace(struct pid_namespace *namespace,
                                      const char *options,struct mount **out)
{
    static const struct vfs_pseudo_provider provider={.root="/proc",.filesystem="proc",.lookup=proc_lookup,
        .write=proc_control_write,.truncate=proc_control_truncate,
        .immediate_write=proc_control_immediate,
        .read=proc_read,.readdir=proc_readdir,.readlink=proc_readlink,
        .get_inode=proc_key_inode,.same_identity=proc_same_identity,
        .get_identity=proc_key_identity,.identity_alive=proc_key_alive,.put_identity=proc_key_put,
        .follow=proc_mount_magic_target,.stat_link=proc_mount_magic_stat,
        .permissions=proc_control_permissions,.access=proc_control_access,.getattr=proc_getattr,
        .open=proc_file_open,.read_open=proc_file_read,.write_open=proc_file_write,
        .owns_write_open=proc_file_owns_write,.close=proc_file_close,
        .poll_open=proc_file_poll,.authorize=proc_key_authorize,
        .entry_visible=proc_entry_visible,.reconfigure=proc_reconfigure,
        .get_instance=proc_instance_get,.put_instance=proc_instance_put,
        .lookup_instance=proc_lookup_instance,.read_instance=proc_read_instance,
        .write_instance=proc_write_instance,.truncate_instance=proc_truncate_instance,
        .immediate_write_instance=proc_immediate_instance,
        .readdir_instance=proc_readdir_instance,.readlink_instance=proc_readlink_instance,
        .get_identity_instance=proc_identity_instance,.follow_instance=proc_follow_instance,
        .stat_link_instance=proc_stat_link_instance,
        .permissions_instance=proc_permissions_instance,.access_instance=proc_access_instance,
        .open_instance=proc_open_instance,.getattr_instance=proc_getattr_instance};
    if(!out)return -EINVAL;
    *out=NULL;
    struct proc_mount_policy policy={0};
    int rc=proc_parse_options(options,&policy);
    if(rc)return rc;
    policy.pid_ns=namespace;
    return vfs_pseudo_mount_new_with_state(&provider,&policy,sizeof(policy),out);
}

/** @copydoc proc_create_vfs_mount_options */
int proc_create_vfs_mount_options(const char *options,struct mount **out)
{
    struct task_struct *caller=sched_current_task();
    return proc_create_vfs_mount_in_namespace(caller ? caller->pid_ns : NULL,options,out);
}

/** @copydoc proc_create_vfs_mount */
int proc_create_vfs_mount(struct mount **out)
{
    return proc_create_vfs_mount_options(NULL,out);
}

/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/pseudo_fs.h>
#include <reliefnt/permissions.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall_internal.h>
#include <linux/errno.h>
#include <linux/mount.h>

struct proc_mount_policy {
    uint32_t gid;
    bool invisible;
};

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
static bool proc_task_visible(const struct proc_mount_policy *policy,struct task *target)
{
    if(!policy->invisible || !target)return true;
    struct task *caller=sched_current_task();
    return task_in_group(caller,policy->gid,false) || proc_stat_mm_visible(caller,target);
}

/** @brief Check an intrinsic proc key against its instance and live identity.
 * @param instance Borrowed proc policy. @param name Intrinsic key.
 * @param identity Optional pinned PID identity. @return Zero or ENOENT.
 */
static int proc_key_authorize(void *instance,const char *name,void *identity)
{
    const char *leaf=NULL;
    struct task *task=identity ? sched_task_identity_task(identity) : proc_view_task(name,&leaf);
    return proc_task_visible(instance,task) ? 0 : -ENOENT;
}

/** @brief Filter process and thread names from instance-specific enumeration.
 * @param instance Borrowed proc policy. @param directory Intrinsic directory.
 * @param name Candidate entry. @return True when the entry is visible.
 */
static bool proc_entry_visible(void *instance,const char *directory,const char *name)
{
    const char *leaf=NULL;
    if(__builtin_strcmp(directory,"/proc") &&
       (!proc_view_task(directory,&leaf) || !leaf || __builtin_strcmp(leaf,"task")))return true;
    if(*name<'0' || *name>'9')return true;
    uint32_t pid=0;
    for(const char *p=name;*p;++p) {
        if(*p<'0' || *p>'9')return true;
        uint32_t digit=(uint32_t)(*p-'0');
        if(pid>(UINT32_MAX-digit)/10)return false;
        pid=pid*10+digit;
    }
    struct task *task=sched_find(pid);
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

static int proc_key_identity(const char *name,void **out,bool *magic)
{
    struct task_identity *identity=NULL;
    int rc=proc_mount_node_identity(name,&identity,magic);*out=identity;return rc;
}
static bool proc_key_alive(void *identity)
{return sched_task_identity_task(identity)!=NULL;}
static void proc_key_put(void *identity)
{sched_task_identity_put(identity);}

/** @brief Create a detached proc mount with its fixed generated providers.
 * @param out Required empty output receiving one owned mount on success.
 * @return Zero or negative errno with provider/PID references rolled back.
 * Execution-owned task context; the configured diagnostic alone admits writes. */
int proc_create_vfs_mount_options(const char *options,struct vfs_mount **out)
{
    static const struct vfs_pseudo_provider provider={.root="/proc",.filesystem="proc",.lookup=proc_lookup,
        .write=proc_control_write,.truncate=proc_control_truncate,
        .immediate_write=proc_control_immediate,
        .read=proc_read,.readdir=proc_readdir,.readlink=proc_readlink,
        .get_identity=proc_key_identity,.identity_alive=proc_key_alive,.put_identity=proc_key_put,
        .follow=proc_mount_magic_target,.stat_link=proc_mount_magic_stat,
        .permissions=proc_control_permissions,.access=proc_control_access,.getattr=proc_getattr,
        .open=proc_file_open,.read_open=proc_file_read,.write_open=proc_file_write,
        .owns_write_open=proc_file_owns_write,.close=proc_file_close,
        .poll_open=proc_file_poll,.authorize=proc_key_authorize,
        .entry_visible=proc_entry_visible,.reconfigure=proc_reconfigure};
    if(!out)return -EINVAL;
    *out=NULL;
    struct proc_mount_policy policy={0};
    int rc=proc_parse_options(options,&policy);
    if(rc)return rc;
    return vfs_pseudo_mount_new_with_state(&provider,&policy,sizeof(policy),out);
}

/** @copydoc proc_create_vfs_mount */
int proc_create_vfs_mount(struct vfs_mount **out)
{
    return proc_create_vfs_mount_options(NULL,out);
}

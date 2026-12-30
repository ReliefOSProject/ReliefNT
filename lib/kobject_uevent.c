/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/kobject.h>
#include <linux/uuid.h>
#include <linux/ctype.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/sprintf.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <reliefnt/netlink.h>
#include <reliefnt/devfs.h>

int add_uevent_var(struct kobj_uevent_env *env, const char *fmt, ...)
{
    if (env->envp_idx >= UEVENT_NUM_ENVP || env->buflen >= UEVENT_BUFFER_SIZE)
        return -ENOMEM;
    int size = UEVENT_BUFFER_SIZE - env->buflen;
    char *dst = env->buf + env->buflen;
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(dst, size, fmt, args);
    va_end(args);
    if (n < 0)
        return n;
    if (n >= size)
        return -ENOMEM;
    env->envp[env->envp_idx++] = dst;
    env->buflen += n + 1;
    return 0;
}
EXPORT_SYMBOL_GPL(add_uevent_var);

static const char *const action_names[KOBJ_MAX] = {
    [KOBJ_ADD] = "add", [KOBJ_REMOVE] = "remove", [KOBJ_CHANGE] = "change",
    [KOBJ_MOVE] = "move", [KOBJ_ONLINE] = "online", [KOBJ_OFFLINE] = "offline",
    [KOBJ_BIND] = "bind", [KOBJ_UNBIND] = "unbind",
};

/* The first string in the datagram is a header, outside the environment.
 * MODALIAS must not cause automatic driver reload after manual unbinding. */
static int broadcast(struct kobj_uevent_env *env, enum kobject_action action, const char *path)
{
    const char *name = action_names[action];
    int ret = add_uevent_var(env, "SEQNUM=%llu",
                            (unsigned long long)atomic64_inc_return(&uevent_seqnum));
    if (ret)
        return ret;
    size_t prefix = strlen(name) + strlen(path) + 2;
    char *msg = kmalloc(prefix + env->buflen, GFP_KERNEL);
    if (!msg)
        return -ENOMEM;
    snprintf(msg, prefix, "%s@%s", name, path);
    size_t size = prefix;
    for (int i = 0; i < env->envp_idx; ++i) {
        const char *entry = env->envp[i];
        if (action == KOBJ_UNBIND && !strncmp(entry, "MODALIAS=", 9))
            continue;
        size_t len = strlen(entry) + 1;
        memcpy(msg + size, entry, len);
        size += len;
    }
    netlink_broadcast_uevent(msg, size);
    kfree(msg);
    return 0;
}

/** @copydoc kobject_uevent_env */
int kobject_uevent_env(struct kobject *obj, enum kobject_action action, char *envp[])
{
    if (!obj || (unsigned int)action >= KOBJ_MAX)
        return -EINVAL;
    if (action == KOBJ_REMOVE)
        obj->state_remove_uevent_sent = 1;
    struct kobject *member = obj;
    while (member && !member->kset)
        member = member->parent;
    if (!member)
        return -EINVAL;
    const struct kset *set = member->kset;
    const struct kset_uevent_ops *ops = set->uevent_ops;
    if (obj->uevent_suppress || (ops && ops->filter && !ops->filter(obj)))
        return 0;
    const char *subsys = ops && ops->name ? ops->name(obj) : kobject_name(&set->kobj);
    if (!subsys)
        return 0;
    char *path = kobject_get_path(obj, GFP_KERNEL);
    if (!path)
        return -ENOMEM;
    struct kobj_uevent_env *env = kzalloc(sizeof(*env), GFP_KERNEL);
    int ret = -ENOMEM;
    if (!env)
        goto out;
    ret = add_uevent_var(env, "ACTION=%s", action_names[action]);
    if (!ret) ret = add_uevent_var(env, "DEVPATH=%s", path);
    if (!ret) ret = add_uevent_var(env, "SUBSYSTEM=%s", subsys);
    for (int i = 0; !ret && envp && envp[i]; ++i)
        ret = add_uevent_var(env, "%s", envp[i]);
    if (!ret && ops && ops->uevent)
        ret = ops->uevent(obj, env);
    if (!ret) {
        if (action == KOBJ_ADD)
            obj->state_add_uevent_sent = 1;
        if (action == KOBJ_CHANGE)
            devtmpfs_notify();
        ret = broadcast(env, action, path);
    }
    kfree(env);
out:
    kfree(path);
    return ret;
}
EXPORT_SYMBOL_GPL(kobject_uevent_env);

int kobject_uevent(struct kobject *obj, enum kobject_action action)
{
    return kobject_uevent_env(obj, action, NULL);
}
EXPORT_SYMBOL_GPL(kobject_uevent);

/** @brief Parse a userspace action and optional UUID followed by key=value pairs. */
int kobject_synth_uevent(struct kobject *kobj, const char *buf, size_t count)
{
    enum kobject_action action;
    char *defaults[] = { "SYNTH_UUID=0", NULL };
    size_t n = 0;
    if (count && (buf[count - 1] == '\0' || buf[count - 1] == '\n')) --count;
    while (n < count && buf[n] != ' ') ++n;
    for (action = 0; action < KOBJ_MAX; ++action)
        if (strlen(action_names[action]) == n && !memcmp(action_names[action], buf, n))
            break;
    if (action == KOBJ_MAX) return -EINVAL;
    if (n == count) return kobject_uevent_env(kobj, action, defaults);

    const char *next = buf + n + 1, *end = buf + count;
    if (end - next < UUID_STRING_LEN || !uuid_is_valid(next)) return -EINVAL;
    struct kobj_uevent_env *env = kzalloc(sizeof(*env), GFP_KERNEL);
    if (!env) return -ENOMEM;
    int rc = -EINVAL;
    if (add_uevent_var(env, "SYNTH_UUID=%.*s", UUID_STRING_LEN, next)) goto out;
    next += UUID_STRING_LEN;
    while (next < end) {
        if (*next++ != ' ') goto out;
        const char *key = next;
        while (next < end && isalnum(*next)) ++next;
        if (next == key || next == end || *next++ != '=') goto out;
        const char *value = next;
        while (next < end && isalnum(*next)) ++next;
        if (next == value || env->envp_idx >= UEVENT_NUM_ENVP - 1 ||
            add_uevent_var(env, "SYNTH_ARG_%.*s", (int)(next - key), key)) goto out;
    }
    rc = kobject_uevent_env(kobj, action, env->envp);
out:
    kfree(env);
    return rc;
}

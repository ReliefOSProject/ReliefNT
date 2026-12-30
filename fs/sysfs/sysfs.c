#include <linux/string.h>
/* Linux sysfs inventory and descriptor-authorized module parameter files. */
#include <reliefos/fs_abi.h>
#include <reliefnt/blkdev.h>
#include <linux/device.h>
#include <linux/blkdev.h>
#include <reliefnt/inventory.h>
#include <reliefnt/platform.h>
#include <reliefnt/smp.h>
#include <reliefnt/storage.h>
#include <reliefnt/text_stream.h>
#include <reliefnt/module.h>
#include <reliefnt/moduleparam.h>
#include <reliefnt/sched.h>
#include "internal.h"

static const char *dmi_fields[] = {"bios_vendor",   "bios_version",    "bios_date",      "sys_vendor",
                                   "product_name",  "product_version", "product_serial", "product_uuid",
                                   "product_sku",   "product_family",  "board_vendor",   "board_name",
                                   "board_version", "board_serial",    "chassis_vendor"};
/** @brief Build a bounded path from a prefix, optional decimal index and suffix. */
static void sys_path(char out[RELIEFOS_FS_PATH_LEN], const char *prefix, int index, const char *suffix)
{
    struct text_stream s = {.buffer = out, .capacity = RELIEFOS_FS_PATH_LEN - 1};
    text_string(&s, prefix);
    if (index >= 0)
        text_unsigned(&s, (uint32_t)index);
    text_string(&s, suffix);
    out[s.written] = 0;
}
/** @brief Visit one generated node, propagating an early match or visitor error. */
static int sys_emit(sys_visit visit, void *ctx, const char *path, enum sysfs_kind attr, uint32_t index,
                    const char *target)
{
    struct sys_node n = {.path=path, .attr=attr, .index=index, .target=target};
    return visit(&n, ctx);
}

/** @brief Enumerate the same namespace used by lookup/readlink/readdir. */
#define SYSFS_MODULE_PATH_LEN (MODULE_NAME_LEN+MODULE_PARAMETER_NAME_LEN+32)
/** @brief Build a bounded sysfs module path from copied registry names. */
static void sys_module_path(char out[SYSFS_MODULE_PATH_LEN],const char *name,const char *suffix)
{
    struct text_stream text={.buffer=out,.capacity=SYSFS_MODULE_PATH_LEN-1};
    text_string(&text,"/sys/module/"); text_string(&text,name); text_string(&text,suffix);
    out[text.written]=0;
}
/** @brief Visit visible descriptors without borrowing an unpinned runtime.
 * @param visit Synchronous visitor, retaining no passed string pointers.
 * @param context Borrowed visitor context.
 * @param name Stable module-name snapshot.
 * @return Visitor status or negative errno. Execution ownership serializes
 * registry changes; each descriptor snapshot balances its own image pin.
 */
static int sys_module_parameters(sys_visit visit,void *context,const char *name)
{
    char path[SYSFS_MODULE_PATH_LEN];int rc;
    for(size_t i=0;;++i) {
        struct module_parameter_info info;rc=module_parameter_at(name,i,&info);
        if(rc==-2)break;
        if(rc)return rc;
        if(!i) {
            sys_module_path(path,name,"/parameters");
            if((rc=sys_emit(visit,context,path,A_DIR,0,NULL)))return rc;
        }
        sys_module_path(path,name,"/parameters/");
        size_t prefix=__builtin_strlen(path),length=__builtin_strlen(info.name);
        __builtin_memcpy(path+prefix,info.name,length+1);
        struct sys_node node={.path=path,.attr=A_MODULE_PARAMETER,.target=name,.parameter=info.name};
        if((rc=visit(&node,context)))return rc;
    }
    return 0;
}
/** @brief Visit real loaded-module attributes using snapshots, never borrowed image pointers. */
static int sys_modules_walk(sys_visit visit,void *context)
{
    int rc;
    if((rc=sys_emit(visit,context,"/sys/module",A_DIR,0,NULL))) return rc;
#ifdef CONFIG_MODULES
    for(size_t i=0;;++i) {
        struct module_status status;
        rc=module_status_at(i,&status);
        if(rc==-2) break;
        if(rc) return rc;
        char path[SYSFS_MODULE_PATH_LEN];
        sys_module_path(path,status.name,"");
        if((rc=sys_emit(visit,context,path,A_DIR,0,NULL))) return rc;
        if((rc=sys_module_parameters(visit,context,status.name)))return rc;
        const char *state=status.state==MODULE_LIVE ? "live" : status.state==MODULE_COMING ? "coming" : "going";
        static const char *const names[]={"/initstate","/refcnt","/coresize","/taint"};
        for(unsigned field=0;field<4;++field) {
            sys_module_path(path,status.name,names[field]);
            struct sys_node node={.path=path,.attr=field==0 || field==3 ? A_TEXT : A_NUMBER,
                .target=field==0 ? state : "",.value=field==1 ? status.references : status.size};
            if((rc=visit(&node,context))) return rc;
        }
        sys_module_path(path,status.name,"/holders");
        if((rc=sys_emit(visit,context,path,A_DIR,0,NULL))) return rc;
        for(size_t holder_index=0;;++holder_index) {
            char holder[MODULE_NAME_LEN];
            rc=module_holder_at(status.name,holder_index,holder);
            if(rc==-2) break;
            if(rc) return rc;
            struct text_stream text={.buffer=path,.capacity=SYSFS_MODULE_PATH_LEN-1};
            text_string(&text,"/sys/module/"); text_string(&text,status.name);
            text_string(&text,"/holders/"); text_string(&text,holder); path[text.written]=0;
            char target[MODULE_NAME_LEN+7];
            text=(struct text_stream){.buffer=target,.capacity=sizeof(target)-1};
            text_string(&text,"../../"); text_string(&text,holder); target[text.written]=0;
            if((rc=sys_emit(visit,context,path,A_LINK,0,target))) return rc;
        }
    }
#endif
    for(size_t i=0;;++i) {
        char name[MODULE_NAME_LEN],path[SYSFS_MODULE_PATH_LEN];
        rc=module_parameter_builtin_at(i,name);if(rc==-2)break;if(rc)return rc;
        sys_module_path(path,name,"");
        if((rc=sys_emit(visit,context,path,A_DIR,0,NULL)))return rc;
        if((rc=sys_module_parameters(visit,context,name)))return rc;
    }
    return 0;
}
/** @brief Walk sysfs nodes, including the empty cgroup2 mountpoint. */
static int sys_walk(struct net *ns, sys_visit visit, void *ctx)
{
    static const char *dirs[] = {"/sys",
                                 "/sys/fs",
                                 "/sys/fs/cgroup",
#ifdef CONFIG_PSTORE
                                 "/sys/fs/pstore",
#endif
                                 "/sys/dev",
                                 "/sys/dev/char",
                                 "/sys/dev/block",
                                 "/sys/block",
                                 "/sys/devices",
                                 "/sys/devices/platform",
                                 "/sys/devices/system",
                                 "/sys/devices/system/cpu",
                                 "/sys/devices/virtual",
                                 "/sys/devices/virtual/dmi",
                                 "/sys/devices/virtual/dmi/id",
                                 "/sys/devices/pci0000:00",
                                 "/sys/bus",
                                 "/sys/class",
                                 "/sys/class/dmi"};
    int ret;
    for (uint32_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i)
        if ((ret = sys_emit(visit, ctx, dirs[i], A_DIR, 0, 0)))
            return ret;
    if ((ret = sys_emit(visit, ctx, "/sys/class/dmi/id", A_LINK, 0, "../../devices/virtual/dmi/id")))
        return ret;
    if((ret=sysfs_network_walk(ns,visit,ctx))) return ret;
    if((ret=sys_modules_walk(visit,ctx))) return ret;
    const struct platform_dmi_info *dmi = platform_dmi();
    char path[RELIEFOS_FS_PATH_LEN];
    for (uint32_t i = 0; i < PLATFORM_DMI_FIELDS; ++i)
        if (dmi->values[i][0]) {
            sys_path(path, "/sys/devices/virtual/dmi/id/", -1, dmi_fields[i]);
            if ((ret = sys_emit(visit, ctx, path, A_DMI, i, 0)))
                return ret;
        }
    const char *sets[] = {"online", "offline", "present", "possible"};
    for (uint32_t i = 0; i < 4; ++i) {
        sys_path(path, "/sys/devices/system/cpu/", -1, sets[i]);
        if ((ret = sys_emit(visit, ctx, path, A_CPUSET, i, 0)))
            return ret;
    }
    for (uint32_t cpu = 0; cpu < smp_cpu_count(); ++cpu) {
        const char *suffixes[] = {"",
                                  "/online",
                                  "/topology",
                                  "/topology/physical_package_id",
                                  "/topology/core_id",
                                  "/topology/thread_siblings_list",
                                  "/topology/core_cpus_list",
                                  "/topology/core_siblings_list",
                                  "/topology/package_cpus_list"};
        const enum sysfs_kind attrs[] = {A_DIR,      A_CPU_ONLINE, A_DIR,          A_PACKAGE,     A_CORE,
                                        A_SIBLINGS, A_SIBLINGS,   A_PACKAGE_LIST, A_PACKAGE_LIST};
        for (uint32_t j = 0; j < sizeof(attrs) / sizeof(attrs[0]); ++j) {
            if (j >= 3 && !cpu_inventory_get(cpu))
                continue;
            sys_path(path, "/sys/devices/system/cpu/cpu", cpu, suffixes[j]);
            if ((ret = sys_emit(visit, ctx, path, attrs[j], cpu, 0)))
                return ret;
        }
    }
    return 0;
}
/**
 * @brief Stream one generated attribute from actual hardware/kernel state.
 * @param n Borrowed resolved node with stable inventory selector.
 * @param s Caller-owned bounded text stream tracking the requested byte range.
 * Task context under namespace/execution ownership; no ownership transfer or
 * fixed whole-file buffer. PCI modalias fields use Linux uppercase hexadecimal
 * consistently with the uevent MODALIAS, while ordinary numeric attributes and
 * BDF paths retain their standard lowercase representations.
 */
static void sys_value(const struct sys_node *n, struct text_stream *s)
{
    const struct cpu_inventory *cpu = cpu_inventory_get(n->index);
    switch (n->attr) {
    case A_TEXT:
        text_string(s,n->target);
        break;
    case A_NUMBER:
        text_unsigned(s,n->value);
        break;
    case A_DMI:
        text_string(s, platform_dmi()->values[n->index]);
        break;
    case A_CPUSET: {
        bool first = true;
        for (uint32_t i = 0; i < smp_cpu_count(); ++i) {
            if (n->index < 2 && smp_cpu_online(i) != (n->index == 0))
                continue;
            if (!first)
                text_string(s, ",");
            text_unsigned(s, i);
            first = false;
        }
        break;
    }
    case A_CPU_ONLINE:
        text_unsigned(s, smp_cpu_online(n->index));
        break;
    case A_PACKAGE:
        text_unsigned(s, cpu->package_id);
        break;
    case A_CORE:
        text_unsigned(s, cpu->core_id);
        break;
    case A_SIBLINGS:
    case A_PACKAGE_LIST: {
        bool first = true;
        for (uint32_t i = 0; i < smp_cpu_count(); ++i) {
            const struct cpu_inventory *other = cpu_inventory_get(i);
            if (!other || !smp_cpu_online(i) || cpu->package_id != other->package_id ||
                (n->attr == A_SIBLINGS && cpu->core_id != other->core_id))
                continue;
            if (!first)
                text_string(s, ",");
            text_unsigned(s, i);
            first = false;
        }
        break;
    }
    default:
        return;
    }
    text_string(s, "\n");
}
struct sys_request {
    const char *path;
    struct storage_node *node;
    struct text_stream stream;
    bool read, link;
};
/** @brief Match a pathname and perform lookup/read/readlink on that exact object. */
static int sys_match(const struct sys_node *n, void *context)
{
    struct sys_request *r = context;
    if (__builtin_strcmp(n->path, r->path))
        return 0;
    uint32_t type = n->attr == A_DIR    ? RELIEFOS_FS_TYPE_DIR
                    : n->attr == A_LINK ? RELIEFOS_FS_TYPE_SYMLINK
                                        : RELIEFOS_FS_TYPE_FILE;
    if (r->node)
        *r->node = (struct storage_node){.type = type,
                                         .flags = STORAGE_NODE_FLAG_PROC | STORAGE_NODE_FLAG_SYSFS,
                                         .size = type == RELIEFOS_FS_TYPE_FILE ? 4096
                                                 : n->attr == A_LINK ? __builtin_strlen(n->target)
                                                                     : 0};
    if (r->link) {
        if (n->attr != A_LINK)
            return -22;
        text_string(&r->stream, n->target);
    } else if (r->read) {
        if (n->attr == A_ERROR)
            return -(int)n->value;
        if (n->attr == A_DIR)
            return -21;
        if (n->attr == A_LINK)
            return -22;
        if(n->attr==A_MODULE_PARAMETER) {
            int rc=module_parameter_read(n->target,n->parameter,r->stream.offset,r->stream.buffer,r->stream.capacity,&r->stream.written);
            return rc ? rc : 1;
        }
        sys_value(n, &r->stream);
    }
    return 1;
}
static unsigned int sysfs_node_type(const struct kernfs_node *kn)
{
    if (kernfs_type(kn) == KERNFS_DIR) return RELIEFOS_FS_TYPE_DIR;
    if (kernfs_type(kn) == KERNFS_LINK) return RELIEFOS_FS_TYPE_SYMLINK;
    return RELIEFOS_FS_TYPE_FILE;
}

/** @brief Resolve a sysfs node without following its final link. */
int sysfs_lookup_instance(void *instance, const char *path, struct storage_node *out)
{
    struct kernfs_node *kn = sysfs_find_node(path);
    if (kn) {
        *out = (struct storage_node){
            .type = sysfs_node_type(kn), .flags = STORAGE_NODE_FLAG_PROC | STORAGE_NODE_FLAG_SYSFS,
            .size = kernfs_type(kn) == KERNFS_FILE ? kn->attr.size :
                    kernfs_type(kn) == KERNFS_LINK ?
                    kernfs_path_from_node(kn->symlink.target_kn, kn->parent, NULL, 0) - 1 : 0,
        };
        kernfs_put(kn);
        return 0;
    }
    struct sys_request r = {.path = path, .node = out};
    int ret = sys_walk(((struct sysfs_instance *)instance)->net_ns, sys_match, &r);
    return ret == 1 ? 0 : ret < 0 ? ret : -2;
}
/** @brief Read a bounded attribute range; caller holds the kernel execution lock. */
int sysfs_read_instance(void *instance, const char *path, uint64_t offset, void *buffer, uint32_t length, uint32_t *out_read)
{
    if (out_read)
        *out_read = 0;
    if (!buffer && length)
        return -22;
    struct kernfs_node *kn = sysfs_find_node(path);
    if (kn) {
        struct kernfs_open_file of = {.kn = kn};
        uint32_t count = 0;
        int rc = sysfs_node_read(&of, offset, buffer, length, &count);
        if (kernfs_type(kn) == KERNFS_FILE && kn->attr.ops->release) kn->attr.ops->release(&of);
        kernfs_put(kn);
        if (out_read) *out_read = count;
        return rc;
    }
    struct sys_request r = {
        .path = path, .read = true, .stream = {.offset = offset, .buffer = buffer, .capacity = length}};
    int ret = sys_walk(((struct sysfs_instance *)instance)->net_ns, sys_match, &r);
    if (out_read && ret == 1)
        *out_read = r.stream.written;
    return ret == 1 ? 0 : ret < 0 ? ret : -2;
}
/** @brief Return truncated symlink bytes, without terminating NUL. */
int sysfs_readlink_instance(void *instance, const char *path, char *buffer, uint32_t capacity)
{
    if (!buffer || !capacity)
        return -22;
    struct kernfs_node *kn = sysfs_find_node(path);
    if (kn) {
        if (kernfs_type(kn) != KERNFS_LINK) { kernfs_put(kn); return -EINVAL; }
        char target[RELIEFOS_FS_PATH_LEN + 1];
        int len = kernfs_path_from_node(kn->symlink.target_kn, kn->parent, target, sizeof(target));
        kernfs_put(kn);
        if (len < 0) return len;
        if ((size_t)len >= sizeof(target)) return -ENAMETOOLONG;
        --len;
        if ((uint32_t)len > capacity) len = capacity;
        memcpy(buffer, target + 1, len);
        return len;
    }
    struct sys_request r = {
        .path = path, .link = true, .stream = {.buffer = buffer, .capacity = capacity}};
    int ret = sys_walk(((struct sysfs_instance *)instance)->net_ns, sys_match, &r);
    return ret == 1 ? (int)r.stream.written : ret < 0 ? ret : -2;
}
struct sys_directory {
    const char *path;
    uint32_t length;
    uint64_t skip;
    struct reliefos_dir_entry *entry;
};
/** @brief Select one immediate child, excluding grandchildren and the parent itself. */
static int sys_child(const struct sys_node *n, void *context)
{
    struct sys_directory *d = context;
    if (__builtin_strncmp(n->path, d->path, d->length) || n->path[d->length] != '/')
        return 0;
    const char *name = n->path + d->length + 1;
    if (!*name)
        return 0;
    for (const char *p = name; *p; ++p)
        if (*p == '/')
            return 0;
    struct kernfs_node *kn = sysfs_find_node(n->path);
    if (kn) { kernfs_put(kn); return 0; }
    if (d->skip) {
        --d->skip;
        return 0;
    }
    *d->entry = (struct reliefos_dir_entry){.type = n->attr == A_DIR    ? RELIEFOS_FS_TYPE_DIR
                                                  : n->attr == A_LINK ? RELIEFOS_FS_TYPE_SYMLINK
                                                                      : RELIEFOS_FS_TYPE_FILE};
    __builtin_memcpy(d->entry->name, name, __builtin_strlen(name) + 1);
    return 1;
}
/** @brief Enumerate exactly the same immediate children visible to lookup. */
int sysfs_readdir_instance(void *instance, const char *path, uint64_t *offset, struct reliefos_dir_entry *entry)
{
    if (!path || !offset || !entry)
        return -22;
    struct storage_node node;
    int ret = sysfs_lookup_instance(instance, path, &node);
    if (ret < 0)
        return ret;
    if (node.type != RELIEFOS_FS_TYPE_DIR)
        return -20;
    struct sys_directory d = {path, (uint32_t)__builtin_strlen(path), *offset, entry};
    struct kernfs_node *dir = sysfs_find_node(path);
    if (dir) {
        struct kernfs_root *root = kernfs_root(dir);
        down_read(&root->kernfs_rwsem);
        for (struct rb_node *rb = rb_first(&dir->dir.children); rb; rb = rb_next(rb)) {
            struct kernfs_node *child = rb_entry(rb, struct kernfs_node, rb);
            if (child->ns) continue;
            if (d.skip) { --d.skip; continue; }
            *entry = (struct reliefos_dir_entry){ .type = sysfs_node_type(child) };
            strscpy(entry->name, child->name, sizeof(entry->name));
            ret = 1;
            break;
        }
        up_read(&root->kernfs_rwsem);
        kernfs_put(dir);
    }
    if (!ret) ret = sys_walk(((struct sysfs_instance *)instance)->net_ns, sys_child, &d);
    if (ret == 1)
        ++*offset;
    return ret;
}

/** @brief Capture the caller's network for the legacy direct inventory API.
 * @return Borrowed current scope, or the permanent initial network before tasks.
 */
static struct sysfs_instance sysfs_current_view(void)
{
    const struct task_struct *task=sched_current_task();
    return (struct sysfs_instance){.net_ns=task && task->nsproxy ? task->nsproxy->net_ns : NULL};
}

/** @copydoc sysfs_lookup */
int sysfs_lookup(const char *path,struct storage_node *out)
{
    struct sysfs_instance view=sysfs_current_view();
    return sysfs_lookup_instance(&view,path,out);
}

/** @copydoc sysfs_read */
int sysfs_read(const char *path,uint64_t offset,void *buffer,uint32_t capacity,uint32_t *read)
{
    struct sysfs_instance view=sysfs_current_view();
    return sysfs_read_instance(&view,path,offset,buffer,capacity,read);
}

/** @copydoc sysfs_readlink */
int sysfs_readlink(const char *path,char *buffer,uint32_t capacity)
{
    struct sysfs_instance view=sysfs_current_view();
    return sysfs_readlink_instance(&view,path,buffer,capacity);
}

/** @copydoc sysfs_readdir */
int sysfs_readdir(const char *path,uint64_t *cursor,struct reliefos_dir_entry *entry)
{
    struct sysfs_instance view=sysfs_current_view();
    return sysfs_readdir_instance(&view,path,cursor,entry);
}

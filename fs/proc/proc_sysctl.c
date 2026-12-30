/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/sysctl.h>
#include <linux/completion.h>
#include <linux/cred.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uio.h>

struct sysctl_entry {
    struct rb_node sibling;
    struct ctl_dir dir;
    struct proc_dir_entry *pde;
    struct sysctl_entry *parent;
    unsigned int refs;
};

struct sysctl_table {
    struct ctl_table_header header;
    struct completion drained;
    struct sysctl_entry *directory;
    struct sysctl_entry *entries[];
};

struct sysctl_file {
    struct ctl_table_header *header;
    const struct ctl_table *table;
    void *event;
};

static struct ctl_table_root sysctl_table_root;
static struct sysctl_entry sysctl_root;
static DEFINE_MUTEX(sysctl_registration_lock);
static DEFINE_SPINLOCK(sysctl_lock);
static const struct proc_ops proc_sys_file_operations;
static char sysctl_dir_tag;

/* Directories share their procfs representation. A leaf may have one
 * binding in each namespace set. Open pins the selected header. */
static struct ctl_node *visible_node(struct sysctl_entry *entry)
{
    if (!entry) return NULL;
    for (struct rb_node *p = rb_first(&entry->dir.root); p; p = rb_next(p)) {
        struct ctl_node *node = rb_entry(p, struct ctl_node, node);
        struct ctl_table_header *head = node->header;
        if (!head->nreg || head->unregistering) continue;
        if (head->set->is_seen && !head->set->is_seen(head->set)) continue;
        if (head->root->lookup && head->root->lookup(head->root) != head->set) continue;
        return node;
    }
    return NULL;
}

bool proc_sys_is_seen(struct proc_dir_entry *de)
{
    /* Called with the proc subtree locked. A directory belonging solely
     * to another netns (for example its veth) must not leak into readdir. */
    if (de->data == &sysctl_dir_tag && !RB_EMPTY_ROOT(&de->subdir)) {
        for (struct rb_node *p = rb_first(&de->subdir); p; p = rb_next(p))
            if (proc_sys_is_seen(rb_entry(p, struct proc_dir_entry, subdir_node))) return true;
        return false;
    }
    if (de->proc_ops != &proc_sys_file_operations) return true;
    spin_lock(&sysctl_lock);
    bool visible = visible_node(de->data) != NULL;
    spin_unlock(&sysctl_lock);
    return visible;
}

void proc_sys_getattr(struct proc_dir_entry *de, umode_t *mode, kuid_t *uid, kgid_t *gid)
{
    *mode = de->mode;
    *uid = de->uid;
    *gid = de->gid;
    if (de->proc_ops != &proc_sys_file_operations) return;
    spin_lock(&sysctl_lock);
    struct ctl_node *node = de->data ? visible_node(de->data) : NULL;
    if (node) {
        struct ctl_table_header *head = node->header;
        *mode = S_IFREG | head->ctl_table[node - head->node].mode;
        if (head->root->set_ownership) head->root->set_ownership(head, uid, gid);
    }
    spin_unlock(&sysctl_lock);
}

static void free_header(struct ctl_table_header *head)
{
    kfree(head->node);
    kfree(container_of(head, struct sysctl_table, header));
}

static void put_header(struct ctl_table_header *head)
{
    spin_lock(&sysctl_lock);
    bool last = !--head->count;
    spin_unlock(&sysctl_lock);
    if (last) free_header(head);
}

static bool use_table(struct ctl_table_header *head)
{
    spin_lock(&sysctl_lock);
    bool active = !head->unregistering;
    if (active) ++head->used;
    spin_unlock(&sysctl_lock);
    return active;
}

static void unuse_table(struct ctl_table_header *head)
{
    spin_lock(&sysctl_lock);
    struct completion *done = !--head->used ? head->unregistering : NULL;
    spin_unlock(&sysctl_lock);
    if (done) complete(done);
}

static int proc_sys_open(struct inode *inode, struct file *file)
{
    struct sysctl_file *state = kzalloc(sizeof(*state), GFP_KERNEL);
    if (!state) return -ENOMEM;
    spin_lock(&sysctl_lock);
    struct ctl_node *node = visible_node(pde_data(inode));
    if (node) {
        state->header = node->header;
        ++state->header->count;
        state->table = &state->header->ctl_table[node - state->header->node];
        if (state->table->poll) state->event = proc_sys_poll_event(state->table->poll);
    }
    spin_unlock(&sysctl_lock);
    if (!node) {
        kfree(state);
        return -ENOENT;
    }
    file->private_data = state;
    return 0;
}

static int proc_sys_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct sysctl_file *state = file->private_data;
    put_header(state->header);
    kfree(state);
    file->private_data = NULL;
    return 0;
}

static bool sysctl_perm(struct ctl_table_header *head, const struct ctl_table *table, bool write)
{
    int mode = head->root->permissions ? head->root->permissions(head, table) : table->mode;
    if (uid_eq(current_euid(), GLOBAL_ROOT_UID)) mode >>= 6;
    else if (in_egroup_p(GLOBAL_ROOT_GID)) mode >>= 3;
    return mode & (write ? 2 : 4);
}

int proc_sys_access(const char *path, unsigned int mask)
{
    struct proc_dir_entry *de = proc_lookup_de(path);
    if (!de) return -EOPNOTSUPP;
    int rc = -EOPNOTSUPP;
    if (de->proc_ops == &proc_sys_file_operations) {
        spin_lock(&sysctl_lock);
        struct ctl_node *node = de->data ? visible_node(de->data) : NULL;
        rc = -ENOENT;
        if (node) {
            struct ctl_table_header *head = node->header;
            const struct ctl_table *t = &head->ctl_table[node - head->node];
            rc = ((mask & 1) || ((mask & 2) && !sysctl_perm(head, t, true)) ||
                  ((mask & 4) && !sysctl_perm(head, t, false))) ? -EACCES : 0;
        }
        spin_unlock(&sysctl_lock);
    }
    pde_put(de);
    return rc;
}

static ssize_t proc_sys_call_handler(struct file *file, struct iov_iter *to, const char __user *from,
                                      size_t count, loff_t *pos)
{
    struct sysctl_file *state = file->private_data;
    struct ctl_table_header *head = state->header;
    if (!use_table(head)) return -ENOENT;
    const struct ctl_table *table = state->table;
    bool write = !to;
    ssize_t ret = -EPERM;
    if (!sysctl_perm(head, table, write)) goto out;
    ret = -EINVAL;
    if (*pos < 0 || !table->proc_handler) goto out;
    /* The handler receives a kernel buffer, including a terminating NUL for
     * writes. Keep the original length separate from the handler's count. */
    if (count > 4096) count = 4096;
    char *buf = kzalloc(count + 1, GFP_KERNEL);
    ret = -ENOMEM;
    if (!buf) goto out;
    if (write && copy_from_user(buf, from, count)) {
        ret = -EFAULT;
        goto free;
    }
    size_t len = count;
    loff_t offset = *pos;
    ret = table->proc_handler(table, write, buf, &len, &offset);
    if (ret) goto free;
    if (len > count) {
        ret = -EIO;
        goto free;
    }
    if (!write && copy_to_iter(buf, len, to) != len) {
        ret = -EFAULT;
        goto free;
    }
    *pos = offset;
    ret = len;
free:
    kfree(buf);
out:
    unuse_table(head);
    return ret;
}

static ssize_t proc_sys_read(struct kiocb *iocb, struct iov_iter *iter)
{
    return proc_sys_call_handler(iocb->ki_filp, iter, NULL, iov_iter_count(iter), &iocb->ki_pos);
}

static ssize_t proc_sys_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
    return proc_sys_call_handler(file, NULL, buf, count, pos);
}

static __poll_t proc_sys_poll(struct file *file, poll_table *wait)
{
    struct sysctl_file *state = file->private_data;
    if (!use_table(state->header)) return POLLERR | POLLHUP;
    struct ctl_table_poll *poll = state->table->poll;
    __poll_t mask = DEFAULT_POLLMASK;
    if (poll) {
        poll_wait(file, &poll->wait, wait);
        void *event = proc_sys_poll_event(poll);
        if (READ_ONCE(state->event) != event) {
            WRITE_ONCE(state->event, event);
            mask = POLLIN | POLLRDNORM | POLLERR | POLLPRI;
        }
    }
    unuse_table(state->header);
    return mask;
}

void proc_sys_poll_notify(struct ctl_table_poll *poll)
{
    if (!poll) return;
    atomic_inc(&poll->event);
    wake_up_interruptible(&poll->wait);
}
EXPORT_SYMBOL_GPL(proc_sys_poll_notify);

static loff_t proc_sys_llseek(struct file *file, loff_t offset, int whence)
{
    loff_t pos;
    if (whence == 0 || whence == 2) pos = offset;
    else if (whence != 1 || __builtin_add_overflow(file->f_pos, offset, &pos)) return -EINVAL;
    if (pos < 0) return -EINVAL;
    return file->f_pos = pos;
}

static const struct proc_ops proc_sys_file_operations = {
    .proc_open = proc_sys_open,
    .proc_release = proc_sys_release,
    .proc_read_iter = proc_sys_read,
    .proc_write = proc_sys_write,
    .proc_poll = proc_sys_poll,
    .proc_lseek = proc_sys_llseek,
};

void setup_sysctl_set(struct ctl_table_set *set, struct ctl_table_root *root,
                      int (*is_seen)(struct ctl_table_set *))
{
    *set = (struct ctl_table_set){ .is_seen = is_seen };
    set->dir.header.root = root;
    set->dir.header.set = set;
    set->dir.header.nreg = 1;
}

void retire_sysctl_set(struct ctl_table_set *set)
{
    set->dir.header.nreg = 0;
}

static int init_base_locked(void)
{
    if (sysctl_root.pde) return 0;
    sysctl_root.pde = proc_mkdir("sys", NULL);
    if (!sysctl_root.pde) return -ENOMEM;
    setup_sysctl_set(&sysctl_table_root.default_set, &sysctl_table_root, NULL);
    sysctl_root.dir.header = sysctl_table_root.default_set.dir.header;
    sysctl_root.refs = 1;
    return 0;
}

int __init sysctl_init_bases(void)
{
    mutex_lock(&sysctl_registration_lock);
    int ret = init_base_locked();
    mutex_unlock(&sysctl_registration_lock);
    return ret;
}
core_initcall(sysctl_init_bases);

/* Directory nodes index children by name. Leaf nodes index the registered
 * tables by set, so duplicate names never shadow a live driver. */
static struct sysctl_entry *get_entry(struct sysctl_entry *parent, const char *name, umode_t mode)
{
    if (!*name || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..") ||
        parent->dir.header.type == SYSCTL_TABLE_TYPE_PERMANENTLY_EMPTY) return NULL;
    struct rb_node *up = NULL, **link = &parent->dir.root.rb_node;
    while (*link) {
        up = *link;
        struct sysctl_entry *item = rb_entry(up, struct sysctl_entry, sibling);
        int cmp = strcmp(name, item->pde->name);
        if (!cmp) {
            if (S_ISDIR(mode) != S_ISDIR(item->pde->mode)) return NULL;
            ++item->refs;
            return item;
        }
        link = cmp < 0 ? &up->rb_left : &up->rb_right;
    }
    struct sysctl_entry *item = kzalloc(sizeof(*item), GFP_KERNEL);
    if (!item) return NULL;
    item->parent = parent;
    item->dir.header.parent = &parent->dir;
    item->dir.header.root = parent->dir.header.root;
    item->dir.header.set = parent->dir.header.set;
    item->refs = 1;
    item->pde = S_ISDIR(mode) ? proc_mkdir_data(name, 0555, parent->pde, &sysctl_dir_tag) :
        proc_create_data(name, mode, parent->pde, &proc_sys_file_operations, item);
    if (!item->pde) {
        kfree(item);
        return NULL;
    }
    ++parent->refs;
    rb_link_node(&item->sibling, up, link);
    rb_insert_color(&item->sibling, &parent->dir.root);
    return item;
}

static void put_entry(struct sysctl_entry *entry)
{
    while (entry && !--entry->refs) {
        struct sysctl_entry *parent = entry->parent;
        rb_erase(&entry->sibling, &parent->dir.root);
        spin_lock(&sysctl_lock);
        if (entry->pde->proc_ops == &proc_sys_file_operations) entry->pde->data = NULL;
        spin_unlock(&sysctl_lock);
        proc_remove(entry->pde);
        kfree(entry);
        entry = parent;
    }
}

static struct sysctl_entry *get_subdir(const char *path)
{
    struct sysctl_entry *dir = &sysctl_root;
    ++dir->refs;
    while (*path) {
        const char *end = strchrnul(path, '/');
        size_t len = end - path;
        if (len > 255 || !len) {
            put_entry(dir);
            return NULL;
        }
        char name[256];
        memcpy(name, path, len);
        name[len] = 0;
        struct sysctl_entry *child = get_entry(dir, name, S_IFDIR | 0555);
        put_entry(dir);
        if (!child) return NULL;
        dir = child;
        path = end + !!*end;
    }
    return dir;
}

static bool insert_binding(struct sysctl_entry *entry, struct ctl_table_header *head, size_t i)
{
    struct rb_root *root = &entry->dir.root;
    struct rb_node *up = NULL, **link = &root->rb_node;
    spin_lock(&sysctl_lock);
    while (*link) {
        up = *link;
        struct ctl_node *node = rb_entry(up, struct ctl_node, node);
        if (node->header->set == head->set) {
            spin_unlock(&sysctl_lock);
            return false;
        }
        link = (uintptr_t)head->set < (uintptr_t)node->header->set ? &up->rb_left : &up->rb_right;
    }
    head->node[i].header = head;
    rb_link_node(&head->node[i].node, up, link);
    rb_insert_color(&head->node[i].node, root);
    spin_unlock(&sysctl_lock);
    return true;
}

static void unlink_bindings(struct sysctl_table *reg)
{
    struct ctl_table_header *head = &reg->header;
    for (int i = 0; i < head->ctl_table_size; ++i) {
        if (head->node[i].header)
            rb_erase(&head->node[i].node, &reg->entries[i]->dir.root);
    }
}

static void release_entries(struct sysctl_table *reg)
{
    for (int i = 0; i < reg->header.ctl_table_size; ++i) put_entry(reg->entries[i]);
    put_entry(reg->directory);
}

static struct ctl_table_header *register_table(struct ctl_table_set *set, const char *path,
                                                 struct ctl_table *table, size_t size, bool empty)
{
    if (!path || size > __INT_MAX__ || (!table && size)) return NULL;
    struct sysctl_table *reg = kzalloc(sizeof(*reg) + size * sizeof(*reg->entries), GFP_KERNEL);
    if (!reg) return NULL;
    init_completion(&reg->drained);
    struct ctl_table_header *head = &reg->header;
    head->ctl_table = table;
    head->ctl_table_arg = table;
    head->ctl_table_size = size;
    head->count = 1;
    head->node = kcalloc(size, sizeof(*head->node), GFP_KERNEL);
    if (size && !head->node) goto fail;
    mutex_lock(&sysctl_registration_lock);
    if (init_base_locked() || !set || !set->dir.header.nreg) goto unlock;
    head->set = set;
    head->root = set->dir.header.root;
    reg->directory = get_subdir(path);
    if (!reg->directory) goto unlock;
    head->parent = &reg->directory->dir;
    if (empty) {
        if (!RB_EMPTY_ROOT(&head->parent->root) || head->parent->header.type) goto rollback;
        head->type = SYSCTL_TABLE_TYPE_PERMANENTLY_EMPTY;
        head->parent->header.type = head->type;
    }
    for (size_t i = 0; i < size; ++i) {
        struct ctl_table *t = &table[i];
        if (!t->procname || !t->proc_handler || (t->mode & ~0666) || t->maxlen < 0) goto rollback;
        struct sysctl_entry *entry = get_entry(reg->directory, t->procname, t->mode);
        reg->entries[i] = entry;
        if (!entry || !insert_binding(entry, head, i)) goto rollback;
    }
    spin_lock(&sysctl_lock);
    head->nreg = 1;
    spin_unlock(&sysctl_lock);
    mutex_unlock(&sysctl_registration_lock);
    return head;

rollback:
    spin_lock(&sysctl_lock);
    head->unregistering = &reg->drained;
    unlink_bindings(reg);
    bool active = head->used;
    spin_unlock(&sysctl_lock);
    mutex_unlock(&sysctl_registration_lock);
    if (active) wait_for_completion(&reg->drained);
    mutex_lock(&sysctl_registration_lock);
    release_entries(reg);
unlock:
    mutex_unlock(&sysctl_registration_lock);
fail:
    put_header(head);
    return NULL;
}

struct ctl_table_header *__register_sysctl_table(struct ctl_table_set *set, const char *path,
                                                 struct ctl_table *table, size_t size)
{
    return register_table(set, path, table, size, false);
}

struct ctl_table_header *register_sysctl_sz(const char *path, struct ctl_table *table, size_t size)
{
    return __register_sysctl_table(&sysctl_table_root.default_set, path, table, size);
}
EXPORT_SYMBOL(register_sysctl_sz);

void __register_sysctl_init(const char *path, struct ctl_table *table, const char *name, size_t size)
{
    if (!register_sysctl_sz(path, table, size))
        pr_err("sysctl: failed to register %s in %s\n", name, path);
}

struct ctl_table_header *register_sysctl_mount_point(const char *path)
{
    return register_table(&sysctl_table_root.default_set, path, NULL, 0, true);
}
EXPORT_SYMBOL(register_sysctl_mount_point);

void unregister_sysctl_table(struct ctl_table_header *head)
{
    if (!head) return;
    struct sysctl_table *reg = container_of(head, struct sysctl_table, header);
    mutex_lock(&sysctl_registration_lock);
    spin_lock(&sysctl_lock);
    head->unregistering = &reg->drained;
    unlink_bindings(reg);
    bool active = head->used;
    spin_unlock(&sysctl_lock);
    if (head->type == SYSCTL_TABLE_TYPE_PERMANENTLY_EMPTY)
        head->parent->header.type = SYSCTL_TABLE_TYPE_DEFAULT;
    mutex_unlock(&sysctl_registration_lock);
    if (active) wait_for_completion(&reg->drained);
    mutex_lock(&sysctl_registration_lock);
    release_entries(reg);
    mutex_unlock(&sysctl_registration_lock);
    put_header(head);
}
EXPORT_SYMBOL(unregister_sysctl_table);

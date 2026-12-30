/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/rbtree.h>
#include <linux/export.h>

/* A zero tag denotes a red link. NULL leaves have black height one. */
static bool red(const struct rb_node *n)
{
    return n && !(n->__rb_parent_color & 1);
}

static void paint(struct rb_node *n, bool black)
{
    if (n) n->__rb_parent_color = (unsigned long)rb_parent(n) | (unsigned long)black;
}

static void reparent(struct rb_node *n, struct rb_node *parent)
{
    if (n) n->__rb_parent_color = (unsigned long)parent | (n->__rb_parent_color & 1);
}

static struct rb_node **branch(struct rb_node *n, bool right)
{
    return right ? &n->rb_right : &n->rb_left;
}

static struct rb_node **incoming(struct rb_root *root, struct rb_node *n)
{
    struct rb_node *p = rb_parent(n);
    return p ? branch(p, p->rb_right == n) : &root->rb_node;
}

/* Promote one child, retaining the colors of both nodes. */
static void promote(struct rb_root *root, struct rb_node *n, bool right)
{
    struct rb_node *top = *branch(n, right);
    struct rb_node *middle = *branch(top, !right);
    *branch(n, right) = middle;
    reparent(middle, n);
    *branch(top, !right) = n;
    reparent(top, rb_parent(n));
    *incoming(root, n) = top;
    reparent(n, top);
}

void rb_insert_color(struct rb_node *node, struct rb_root *root)
{
    struct rb_node *parent;
    while (red(parent = rb_parent(node))) {
        struct rb_node *grand = rb_parent(parent);
        bool right = grand->rb_right == parent;
        struct rb_node *uncle = *branch(grand, !right);
        if (red(uncle)) {
            paint(parent, true);
            paint(uncle, true);
            paint(grand, false);
            node = grand;
            continue;
        }
        if (*branch(parent, !right) == node) {
            promote(root, parent, !right);
            parent = node;
        }
        paint(parent, true);
        paint(grand, false);
        promote(root, grand, right);
        break;
    }
    paint(root->rb_node, true);
}
EXPORT_SYMBOL(rb_insert_color);

void rb_replace_node(struct rb_node *victim, struct rb_node *replacement, struct rb_root *root)
{
    *replacement = *victim;
    reparent(replacement->rb_left, replacement);
    reparent(replacement->rb_right, replacement);
    *incoming(root, victim) = replacement;
}
EXPORT_SYMBOL(rb_replace_node);

/* Repair the path whose black height fell when a black leaf left the tree. */
static void repair(struct rb_root *root, struct rb_node *parent, struct rb_node *child)
{
    while (parent && !red(child)) {
        bool right = child == parent->rb_left;
        struct rb_node *peer = *branch(parent, right);
        if (red(peer)) {
            paint(peer, true);
            paint(parent, false);
            promote(root, parent, right);
            peer = *branch(parent, right);
        }
        if (!red(*branch(peer, right))) {
            if (!red(*branch(peer, !right))) {
                paint(peer, false);
                child = parent;
                parent = rb_parent(child);
                continue;
            }
            paint(*branch(peer, !right), true);
            paint(peer, false);
            promote(root, peer, !right);
            peer = *branch(parent, right);
        }
        paint(peer, !red(parent));
        paint(parent, true);
        paint(*branch(peer, right), true);
        promote(root, parent, right);
        return;
    }
    paint(child, true);
}

void rb_erase(struct rb_node *node, struct rb_root *root)
{
    struct rb_node *out = node;
    if (node->rb_left && node->rb_right) {
        out = node->rb_right;
        while (out->rb_left) out = out->rb_left;
    }
    bool lost_black = !red(out);
    struct rb_node *child = out->rb_left ? out->rb_left : out->rb_right;
    struct rb_node *parent = rb_parent(out);
    *incoming(root, out) = child;
    reparent(child, parent);
    if (node != out) {
        rb_replace_node(node, out, root);
        if (parent == node) parent = out;
    }
    if (lost_black) repair(root, parent, child);
}
EXPORT_SYMBOL(rb_erase);

static struct rb_node *extreme(struct rb_node *node, bool right)
{
    while (node && *branch(node, right)) node = *branch(node, right);
    return node;
}

struct rb_node *rb_first(const struct rb_root *root)
{
    return extreme(root->rb_node, false);
}
EXPORT_SYMBOL(rb_first);

struct rb_node *rb_last(const struct rb_root *root)
{
    return extreme(root->rb_node, true);
}
EXPORT_SYMBOL(rb_last);

static struct rb_node *neighbor(const struct rb_node *node, bool right)
{
    if (RB_EMPTY_NODE(node)) return NULL;
    struct rb_node *subtree = right ? node->rb_right : node->rb_left;
    if (subtree) return extreme(subtree, !right);
    struct rb_node *up = rb_parent(node);
    while (up && *branch(up, right) == node) {
        node = up;
        up = rb_parent(node);
    }
    return up;
}

struct rb_node *rb_next(const struct rb_node *node)
{
    return neighbor(node, true);
}
EXPORT_SYMBOL(rb_next);

struct rb_node *rb_prev(const struct rb_node *node)
{
    return neighbor(node, false);
}
EXPORT_SYMBOL(rb_prev);

static struct rb_node *first_leaf(struct rb_node *node)
{
    while (node && (node->rb_left || node->rb_right))
        node = node->rb_left ? node->rb_left : node->rb_right;
    return node;
}

struct rb_node *rb_first_postorder(const struct rb_root *root)
{
    return first_leaf(root->rb_node);
}
EXPORT_SYMBOL(rb_first_postorder);

struct rb_node *rb_next_postorder(const struct rb_node *node)
{
    struct rb_node *p = rb_parent(node);
    if (p && p->rb_left == node && p->rb_right) return first_leaf(p->rb_right);
    return p;
}
EXPORT_SYMBOL(rb_next_postorder);

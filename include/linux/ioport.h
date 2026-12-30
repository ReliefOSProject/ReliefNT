/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_IOPORT_H
#define RELIEFNT_LINUX_IOPORT_H
#include <linux/types.h>

struct resource {
    resource_size_t start, end;
    const char *name;
    unsigned long flags, desc;
    struct resource *parent, *sibling, *child;
};

#define IORESOURCE_IRQ_HIGHEDGE (1UL << 0)
#define IORESOURCE_IRQ_LOWEDGE (1UL << 1)
#define IORESOURCE_IRQ_HIGHLEVEL (1UL << 2)
#define IORESOURCE_IRQ_LOWLEVEL (1UL << 3)
#define IORESOURCE_IRQ_SHAREABLE (1UL << 4)
#define IORESOURCE_IRQ_OPTIONAL (1UL << 5)
#define IORESOURCE_IRQ_WAKECAPABLE (1UL << 6)
#define IORESOURCE_MEM_WRITEABLE (1UL << 0)
#define IORESOURCE_IO_16BIT_ADDR (1UL << 0)
#define IORESOURCE_IO_FIXED (1UL << 1)
#define IORESOURCE_TYPE_BITS 0x00001f00UL
#define IORESOURCE_IO        0x00000100UL
#define IORESOURCE_MEM       0x00000200UL
#define IORESOURCE_IRQ       0x00000400UL
#define IORESOURCE_DMA       0x00000800UL
#define IORESOURCE_BUS       0x00001000UL
#define IORESOURCE_PREFETCH  0x00002000UL
#define IORESOURCE_READONLY  0x00004000UL
#define IORESOURCE_CACHEABLE 0x00008000UL
#define IORESOURCE_ROM_ENABLE (1UL << 0)
#define IORESOURCE_PCI_FIXED  (1UL << 4)
#define IORESOURCE_SIZEALIGN 0x00040000UL
#define IORESOURCE_STARTALIGN 0x00080000UL
#define IORESOURCE_MEM_64    0x00100000UL
#define IORESOURCE_WINDOW    0x00200000UL
#define IORESOURCE_EXCLUSIVE 0x08000000UL
#define IORESOURCE_UNSET     0x20000000UL
#define IORESOURCE_DISABLED  0x10000000UL
#define IORESOURCE_BUSY      0x80000000UL

#define DEFINE_RES_NAMED(s, n, label, type) \
    { .start = (s), .end = (s) + (n) - 1, .name = (label), .flags = (type) }
#define DEFINE_RES_MEM_NAMED(s, n, name) DEFINE_RES_NAMED(s, n, name, IORESOURCE_MEM)
#define DEFINE_RES_IRQ_NAMED(irq, name) DEFINE_RES_NAMED(irq, 1, name, IORESOURCE_IRQ)
#define DEFINE_RES_IO_NAMED(s, n, name) DEFINE_RES_NAMED(s, n, name, IORESOURCE_IO)
#define DEFINE_RES_MEM(s, n) DEFINE_RES_NAMED(s, n, NULL, IORESOURCE_MEM)
#define DEFINE_RES_IO(s, n) DEFINE_RES_NAMED(s, n, NULL, IORESOURCE_IO)
#define DEFINE_RES_IRQ(irq) DEFINE_RES_NAMED(irq, 1, NULL, IORESOURCE_IRQ)

static inline resource_size_t resource_size(const struct resource *res)
{
    return res->end - res->start + 1;
}
static inline unsigned long resource_type(const struct resource *res)
{
    return res->flags & IORESOURCE_TYPE_BITS;
}
static inline bool resource_contains(const struct resource *a, const struct resource *b)
{
    return !((a->flags | b->flags) & IORESOURCE_UNSET) &&
           resource_type(a) == resource_type(b) && a->start <= b->start && a->end >= b->end;
}
static inline bool resource_overlaps(const struct resource *a, const struct resource *b)
{
    return a->start <= b->end && a->end >= b->start;
}

extern struct resource ioport_resource, iomem_resource;
typedef resource_size_t (*resource_alignf)(void *data, const struct resource *res,
                                            resource_size_t size, resource_size_t align);
int allocate_resource(struct resource *root, struct resource *new_res, resource_size_t size,
                      resource_size_t min, resource_size_t max, resource_size_t align,
                      resource_alignf alignf, void *data);
int adjust_resource(struct resource *res, resource_size_t start, resource_size_t size);
struct resource *lookup_resource(struct resource *root, resource_size_t start);
resource_size_t resource_alignment(struct resource *res);
int request_resource(struct resource *root, struct resource *res);
int release_resource(struct resource *res);
int remove_resource(struct resource *res);
struct resource *__request_region(struct resource *parent, resource_size_t start,
                                  resource_size_t size, const char *name, int flags);
void __release_region(struct resource *parent, resource_size_t start, resource_size_t size);
#define request_region(s, n, name) __request_region(&ioport_resource, s, n, name, 0)
#define request_mem_region(s, n, name) __request_region(&iomem_resource, s, n, name, 0)
#define release_region(s, n) __release_region(&ioport_resource, s, n)
#define release_mem_region(s, n) __release_region(&iomem_resource, s, n)

struct device;
struct resource *__devm_request_region(struct device *dev, struct resource *parent,
                                       resource_size_t start, resource_size_t n,
                                       const char *name);
void __devm_release_region(struct device *dev, struct resource *parent,
                           resource_size_t start, resource_size_t n);
#define devm_request_region(dev, s, n, name) \
    __devm_request_region(dev, &ioport_resource, s, n, name)
#define devm_request_mem_region(dev, s, n, name) \
    __devm_request_region(dev, &iomem_resource, s, n, name)
#define devm_release_region(dev, s, n) __devm_release_region(dev, &ioport_resource, s, n)
#define devm_release_mem_region(dev, s, n) __devm_release_region(dev, &iomem_resource, s, n)
#endif

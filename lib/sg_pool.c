/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/scatterlist.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>

/* Inline entries stay with the command. If more are needed, the inline
 * chunk's last entry links to an allocation owned by the scatterlist. */
int sg_alloc_table_chained(struct sg_table *table, int nents, struct scatterlist *first_chunk,
                           unsigned int nents_first_chunk)
{
    if (!table || nents <= 0 || (nents_first_chunk && !first_chunk))
        return -EINVAL;
    unsigned int count = nents;
    if (count <= nents_first_chunk) {
        sg_init_table(first_chunk, count);
    } else if (nents_first_chunk > 1) {
        unsigned int extra = count - nents_first_chunk + 1;
        struct scatterlist *rest = kmalloc_array(extra, sizeof(*rest), GFP_ATOMIC);
        if (!rest)
            return -ENOMEM;
        sg_init_table(rest, extra);
        sg_init_table(first_chunk, nents_first_chunk);
        sg_chain(first_chunk, nents_first_chunk, rest);
    } else {
        return sg_alloc_table(table, count, GFP_ATOMIC);
    }
    *table = (struct sg_table){ .sgl = first_chunk, .nents = count, .orig_nents = count };
    return 0;
}
EXPORT_SYMBOL_GPL(sg_alloc_table_chained);

void sg_free_table_chained(struct sg_table *table, unsigned int nents_first_chunk)
{
    if (table->orig_nents > nents_first_chunk) {
        if (nents_first_chunk > 1)
            kfree(sg_chain_ptr(&table->sgl[nents_first_chunk - 1]));
        else
            kfree(table->sgl);
    }
    *table = (struct sg_table){0};
}
EXPORT_SYMBOL_GPL(sg_free_table_chained);

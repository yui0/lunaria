/* SPDX-License-Identifier: 0BSD */
#ifndef DYNARMIC_BLOCK_RANGE_INDEX_H
#define DYNARMIC_BLOCK_RANGE_INDEX_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct dynarmic_block_range_chunk;
/* Closed intervals of guest addresses, hashed by the granule their first
 * address is in.  A game translates hundreds of thousands of blocks per engine
 * and most are a few dozen bytes long, so a range is one 24-byte node of a
 * chain and a query looks only at the granules a range reaching it can start in.
 * The caller zero-initializes the index and serializes access. */
struct dynarmic_block_range_index {
    uint32_t *heads;                          /* node number + 1; bucket_mask + 1 of them */
    struct dynarmic_block_range_chunk **chunks;
    uint32_t bucket_mask, count, chunk_capacity;
    uint64_t longest;                         /* the largest last - first */
};
typedef void (*dynarmic_block_range_visit)(uint64_t location, void *context);

/* Adding a range that is there already does nothing.  0 when out of memory. */
int dynarmic_block_range_add(struct dynarmic_block_range_index *index,
                            uint64_t first, uint64_t last, uint64_t location);
void dynarmic_block_range_clear(struct dynarmic_block_range_index *index);
/* Every range that meets [first, last], in no particular order. */
void dynarmic_block_range_query(const struct dynarmic_block_range_index *index,
                              uint64_t first, uint64_t last,
                              dynarmic_block_range_visit visit, void *context);

#ifdef __cplusplus
}
#endif
#endif

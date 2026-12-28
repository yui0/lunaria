/* SPDX-License-Identifier: 0BSD */
#include "dynarmic/backend/block_range_index.h"

#include <stdlib.h>
#include <string.h>

enum { GRANULE_BITS = 7, CHUNK_BITS = 10, FIRST_BUCKETS = 256 };

struct node {
    uint64_t first, location;
    uint32_t length;                          /* last - first */
    uint32_t next;                            /* node number + 1 */
};
struct dynarmic_block_range_chunk {
    struct node nodes[1u << CHUNK_BITS];
};

static struct node *node_at(const struct dynarmic_block_range_index *index, uint32_t number) {
    return &index->chunks[number >> CHUNK_BITS]->nodes[number & ((1u << CHUNK_BITS) - 1)];
}

static uint32_t *bucket(const struct dynarmic_block_range_index *index, uint64_t granule) {
    return &index->heads[(uint32_t)((granule * 0x9E3779B97F4A7C15u) >> 32) & index->bucket_mask];
}

/* Room for one more node, and at most one node per bucket on average. */
static int grow(struct dynarmic_block_range_index *index) {
    const uint32_t chunk = index->count >> CHUNK_BITS;
    if (!(index->count & ((1u << CHUNK_BITS) - 1))) {
        if (chunk == index->chunk_capacity) {
            const uint32_t capacity = chunk ? chunk * 2 : 16;
            void *chunks = realloc(index->chunks, capacity * sizeof *index->chunks);
            if (!chunks) return 0;
            index->chunks = chunks;
            index->chunk_capacity = capacity;
        }
        if (!(index->chunks[chunk] = malloc(sizeof **index->chunks))) return 0;
    }
    if (!index->heads || index->count > index->bucket_mask) {
        const uint32_t buckets = index->heads ? (index->bucket_mask + 1) * 2 : FIRST_BUCKETS;
        uint32_t *heads = calloc(buckets, sizeof *heads);
        if (!heads) {
            if (!(index->count & ((1u << CHUNK_BITS) - 1))) free(index->chunks[chunk]);
            return 0;
        }
        free(index->heads);
        index->heads = heads;
        index->bucket_mask = buckets - 1;
        for (uint32_t i = 0; i < index->count; ++i) {
            struct node *node = node_at(index, i);
            uint32_t *head = bucket(index, node->first >> GRANULE_BITS);
            node->next = *head;
            *head = i + 1;
        }
    }
    return 1;
}

static int add(struct dynarmic_block_range_index *index,
               uint64_t first, uint32_t length, uint64_t location) {
    if (index->heads) {
        for (uint32_t i = *bucket(index, first >> GRANULE_BITS); i;) {
            const struct node *node = node_at(index, i - 1);
            if (node->first == first && node->location == location && node->length == length) return 1;
            i = node->next;
        }
    }
    if (!grow(index)) return 0;
    uint32_t *head = bucket(index, first >> GRANULE_BITS);
    *node_at(index, index->count) = (struct node){first, location, length, *head};
    *head = ++index->count;
    if (length > index->longest) index->longest = length;
    return 1;
}

int dynarmic_block_range_add(struct dynarmic_block_range_index *index,
                            uint64_t first, uint64_t last, uint64_t location) {
    if (first > last) return 1;
    /* No block is 4 GiB long; a caller's range still may be. */
    for (; last - first > UINT32_MAX; first += (uint64_t)UINT32_MAX + 1)
        if (!add(index, first, UINT32_MAX, location)) return 0;
    return add(index, first, (uint32_t)(last - first), location);
}

void dynarmic_block_range_clear(struct dynarmic_block_range_index *index) {
    for (uint32_t i = 0; i << CHUNK_BITS < index->count; ++i) free(index->chunks[i]);
    free(index->chunks);
    free(index->heads);
    memset(index, 0, sizeof *index);
}

void dynarmic_block_range_query(const struct dynarmic_block_range_index *index,
                               uint64_t first, uint64_t last,
                               dynarmic_block_range_visit visit, void *context) {
    if (first > last || !index->count) return;
    const uint64_t begin = (first > index->longest ? first - index->longest : 0) >> GRANULE_BITS;
    const uint64_t end = last >> GRANULE_BITS;
    if (end - begin >= index->count) {        /* fewer ranges than granules: look at them all */
        for (uint32_t i = 0; i < index->count; ++i) {
            const struct node *node = node_at(index, i);
            if (node->first <= last && node->first + node->length >= first) visit(node->location, context);
        }
        return;
    }
    for (uint64_t granule = begin; granule <= end; ++granule) {
        for (uint32_t i = *bucket(index, granule); i;) {
            const struct node *node = node_at(index, i - 1);
            /* The chain may hold other granules' ranges: each is seen from its own. */
            if (node->first >> GRANULE_BITS == granule && node->first <= last &&
                node->first + node->length >= first) visit(node->location, context);
            i = node->next;
        }
    }
}

/* SPDX-License-Identifier: 0BSD */
#ifndef DYNARMIC_CODE_CACHE_SEGMENT_H
#define DYNARMIC_CODE_CACHE_SEGMENT_H

#include <stddef.h>

enum { DYNARMIC_CODE_CACHE_SEGMENTS = 4 };

struct dynarmic_code_cache_segment {
    size_t size;
    unsigned index;
    unsigned used;
};

static inline struct dynarmic_code_cache_segment dynarmic_code_cache_segment_init(size_t capacity) {
    struct dynarmic_code_cache_segment segment = {capacity / DYNARMIC_CODE_CACHE_SEGMENTS, 0, 1};
    return segment;
}

/* Returns the offset of the next segment. It needs retiring only after the
 * initial pass through the buffer. Offsets are relative to the JIT prelude. */
static inline size_t dynarmic_code_cache_segment_advance(struct dynarmic_code_cache_segment *segment,
                                                         int *retire) {
    segment->index = (segment->index + 1) % DYNARMIC_CODE_CACHE_SEGMENTS;
    *retire = segment->used == DYNARMIC_CODE_CACHE_SEGMENTS;
    if (!*retire) ++segment->used;
    return segment->index * segment->size;
}

#endif

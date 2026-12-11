/* SPDX-License-Identifier: 0BSD */
#ifndef DYNARMIC_X64_REG_LOCATION_INDEX_H
#define DYNARMIC_X64_REG_LOCATION_INDEX_H

#include <stdint.h>

enum {
    DYNARMIC_REG_LOCATION_WORDS = 2,
    DYNARMIC_REG_LOCATION_HINTS = 256,
};

struct dynarmic_reg_location_index {
    uint64_t live[DYNARMIC_REG_LOCATION_WORDS];
    uint64_t pending[DYNARMIC_REG_LOCATION_WORDS];
    /* A hint is the location plus one. A collision or move can stale it. */
    uint8_t hints[DYNARMIC_REG_LOCATION_HINTS];
};

static inline void dynarmic_reg_location_touch(struct dynarmic_reg_location_index *index,
                                               unsigned location)
{
    unsigned word = location / 64u;
    uint64_t bit = UINT64_C(1) << (location % 64u);
    index->live[word] |= bit;
    index->pending[word] |= bit;
}

static inline uint8_t *dynarmic_reg_location_hint(struct dynarmic_reg_location_index *index,
                                                  unsigned name)
{
    return &index->hints[name % DYNARMIC_REG_LOCATION_HINTS];
}

#endif

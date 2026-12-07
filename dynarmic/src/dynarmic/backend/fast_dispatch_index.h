/* SPDX-License-Identifier: 0BSD */
#ifndef DYNARMIC_FAST_DISPATCH_INDEX_H
#define DYNARMIC_FAST_DISPATCH_INDEX_H

#include <stddef.h>
#include <stdint.h>

enum { DYNARMIC_DISPATCH_PC_SHIFT = 2, DYNARMIC_DISPATCH_FOLD_SHIFT = 16 };

/* ARM instructions are four bytes apart. The index locates a possible hit;
 * the caller still compares the complete location descriptor. */
static inline size_t dynarmic_fast_dispatch_index(uint64_t pc, size_t mask) {
    return ((pc ^ (pc >> DYNARMIC_DISPATCH_FOLD_SHIFT)) >> DYNARMIC_DISPATCH_PC_SHIFT) & mask;
}

#endif

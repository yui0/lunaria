#ifndef LUNA_HASH_TABLES_H
#define LUNA_HASH_TABLES_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* A64 instruction addresses are four-byte aligned. Mix the instruction
 * number so functions with the same page offset use different slots. */
enum { LUNA_HOOK_BITS = 10, LUNA_HOOK_SLOTS = 1u << LUNA_HOOK_BITS };

struct luna_hook_index {
  uint64_t entries[LUNA_HOOK_SLOTS];
};

static inline unsigned luna_hook_bucket(uint32_t pc)
{
  return ((pc >> 2) * UINT32_C(0x9e3779b1)) >> (32 - LUNA_HOOK_BITS);
}

/* Entries are never removed. The first empty slot ends a lookup, even
 * when another thread is registering a newly loaded library. */
static inline uint32_t luna_hook_lookup(const struct luna_hook_index *index, uint32_t pc)
{
  unsigned slot = luna_hook_bucket(pc);
  for (unsigned n = 0; n < LUNA_HOOK_SLOTS; ++n) {
    uint64_t entry = __atomic_load_n(&index->entries[slot], __ATOMIC_ACQUIRE);
    if (!entry) return 0;
    if ((uint32_t)entry == pc) return (uint32_t)(entry >> 32);
    slot = (slot + 1) & (LUNA_HOOK_SLOTS - 1);
  }
  return 0;
}

/* Publish the address and handler together, after the site's metadata.
 * Aliases keep the handler installed by the first definition. */
static inline int luna_hook_insert(struct luna_hook_index *index, uint32_t pc, uint32_t handler)
{
  if (!pc || !handler) return 0;
  const uint64_t entry = ((uint64_t)handler << 32) | pc;
  unsigned slot = luna_hook_bucket(pc);
  for (unsigned n = 0; n < LUNA_HOOK_SLOTS; ++n) {
    uint64_t prev = 0;
    if (__atomic_compare_exchange_n(&index->entries[slot], &prev, entry, 0,
                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 1;
    if ((uint32_t)prev == pc) return 0;
    slot = (slot + 1) & (LUNA_HOOK_SLOTS - 1);
  }
  return 0;
}

/* Each sparse map entry has a four-byte key, value, next index and bucket.
 * Stage one batch before writing guest memory. A full batch leaves the
 * first unvisited node for the next iteration or guest array growth. */
static inline int luna_chain_collect(const uint8_t *nodes, uint32_t count,
                                     uint32_t *cursor, uint32_t key,
                                     uint32_t *values, int room)
{
  uint32_t node = *cursor;
  int used = 0;
  for (uint32_t visited = 0; node != UINT32_MAX && used < room; ++visited) {
    if (node >= count || visited >= count) return -1;
    const uint8_t *entry = nodes + (size_t)node * 16;
    uint32_t k;
    memcpy(&k, entry, 4);
    if (k == key) memcpy(values + used++, entry + 4, 4);
    memcpy(&node, entry + 8, 4);
  }
  *cursor = node;
  return used;
}

#endif

/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/* Small, freestanding initialization entry points. gen-guest-init.py compiles
 * one operation at a time from this same C source for each Android ABI. */
#if defined(LUNARIA_GUEST_INIT)
/* Raw Linux/Android futex ABI, shared by freestanding guest C helpers. */
static __attribute__((always_inline)) inline void
guest_futex(unsigned *control,unsigned operation,unsigned value)
{
#if defined(__aarch64__)
  register unsigned *a0 __asm__("x0")=control;
  register unsigned long a1 __asm__("x1")=operation;
  register unsigned long a2 __asm__("x2")=value;
  register unsigned long a3 __asm__("x3")=0;
  register unsigned long number __asm__("x8")=98;
  __asm__ volatile("svc #0" : "+r"(a0)
                   : "r"(a1),"r"(a2),"r"(a3),"r"(number) : "memory","cc");
#elif defined(__arm__)
  register unsigned *a0 __asm__("r0")=control;
  register unsigned a1 __asm__("r1")=operation;
  register unsigned a2 __asm__("r2")=value;
  register unsigned a3 __asm__("r3")=0;
  register unsigned number __asm__("r7")=240;
  __asm__ volatile("svc #0" : "+r"(a0)
                   : "r"(a1),"r"(a2),"r"(a3),"r"(number) : "memory","cc");
#else
#error Android ARM guest target required
#endif
}


#if LUNA_GUARD_OPERATION == 0
/* A completed once needs only an acquire load. Keep the stack frame
 * for the indirect initializer call on the slow path. */
#if defined(__aarch64__)
__attribute__((noinline))
#else
__attribute__((always_inline))
#endif
static int guest_once_slow(unsigned *,void (*)(void));

int luna_guest_pthread_once(unsigned *control,void (*initialize)(void))
{
  if (__builtin_expect(__atomic_load_n(control,__ATOMIC_ACQUIRE)==2,1)) return 0;
  return guest_once_slow(control,initialize);
}

static int guest_once_slow(unsigned *control,void (*initialize)(void))
{
  for (;;) {
    unsigned expected=0;
    if (__atomic_compare_exchange_n(control,&expected,1,1,
                                    __ATOMIC_ACQUIRE,__ATOMIC_ACQUIRE)) {
      initialize();
      __atomic_store_n(control,2,__ATOMIC_RELEASE);
      guest_futex(control,129,0x7fffffff); /* FUTEX_WAKE_PRIVATE */
      return 0;
    }
    if (expected==1) guest_futex(control,128,1); /* FUTEX_WAIT_PRIVATE */
    if (__builtin_expect(__atomic_load_n(control,__ATOMIC_ACQUIRE)==2,1)) return 0;
  }
}
#endif

#if LUNA_GUARD_OPERATION == 1
int luna_guest_cxa_guard_acquire(unsigned *guard)
{
  unsigned state=__atomic_load_n(guard,__ATOMIC_ACQUIRE);
  for (;;) {
    if ((state&0xff) || (state&0x100)) return 0;
    if (!(state&0x200)) {
      if (__atomic_compare_exchange_n(guard,&state,0x200,1,
                                      __ATOMIC_ACQUIRE,__ATOMIC_ACQUIRE)) return 1;
      continue;
    }
    if (!(state&0x400)) {
      unsigned waiting=state|0x400;
      if (!__atomic_compare_exchange_n(guard,&state,waiting,1,
                                       __ATOMIC_ACQUIRE,__ATOMIC_ACQUIRE)) continue;
      state=waiting;
    }
    guest_futex(guard,128,state);
    state=__atomic_load_n(guard,__ATOMIC_ACQUIRE);
  }
}
#elif LUNA_GUARD_OPERATION == 2 || LUNA_GUARD_OPERATION == 3
int luna_guest_cxa_guard_finish(unsigned *guard)
{
  unsigned state=__atomic_exchange_n(guard,LUNA_GUARD_OPERATION==2 ? 0x101 : 0,
                                     __ATOMIC_RELEASE);
  if (state&0x400) guest_futex(guard,129,0x7fffffff);
  return 0;
}
#endif

#else /* ordinary guest libc / host-shared heap */
/*
 * Guest-side platform code: compiled for AArch64 Android and loaded into the
 * emulated process as liblunaria_guest.so (`make guestlib`).
 *
 * Everything here is the part of Android's libc that a device runs as plain
 * code inside the process and that the emulator used to answer with a trap.
 * A trap costs a JIT exit, a dispatcher round trip and the host handler; the
 * function itself is a few dozen instructions.  Called tens of thousands of
 * times a second, the exits were the work.
 *
 * Rules for this file:
 *   - plain C with no system calls on any fast path;
 *   - state that the emulator also reads or writes lives in guest memory, and
 *     the code that touches it is in the shared part below;
 *   - the emulator binds the exports in preference to its own handlers and
 *     publishes the shared state into the two variables at load.
 *   - link with -Bsymbolic: internal calls and heap-control references belong
 *     to this provider. Rebinding realloc's malloc call to another libc would
 *     split allocation ownership even when callers resolve realloc correctly.
 *
 * The file has two parts.  The first is the guest process's malloc heap,
 * which the emulator's own handlers must also use on the same bytes: the
 * emulator compiles just that part by defining LUNARIA_GUEST_SHARED before
 * including this file (src/arm_exec.cpp).  The second part, the exported
 * libc entry points, is guest-only.
 *
 * ---- heap ---------------------------------------------------------------
 *
 * On a device malloc is code inside the process: a call is a few dozen
 * instructions, never a trap.  Answering it with an SVC made every
 * allocation leave the JIT, and during a UE load that is tens of thousands of
 * exits a second.  So the allocator runs in the guest (this file, built as
 * liblunaria_guest.so), while the emulator's own handlers that must
 * hand the guest memory (NewStringUTF, strdup, …) use the very same functions
 * on the very same bytes.  There is one heap, not two that must never meet.
 *
 * Everything the allocator owns lives in guest memory: the control block
 * below at the start of the heap window, the boundary tags in front of every
 * block and the free-list links inside free blocks.  Addresses are 32-bit
 * offsets into the 4 GiB image window; `lh_heap.mem` says where that window
 * starts in the address space of whoever is running the code (the host's
 * reservation, or the guest's own view of it — the same number under the A64
 * identity mapping).
 *
 * Mutual exclusion is bionic's own mutex protocol on a word in the control
 * block: 0 unlocked, 1 locked, 2 locked with waiters.  A guest waiter sleeps
 * in FUTEX_WAIT on that word and the unlocker wakes one with FUTEX_WAKE, the
 * same system calls a device's libc makes; the emulator's handlers take the
 * same word by compare-and-swap and wake guest waiters through the emulator's
 * futex table.  The holder is recorded beside it so a waiter can ask the
 * scheduler to run the holder.
 */

#ifndef LUNARIA_LIB_GUEST_C
#define LUNARIA_LIB_GUEST_C

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>


#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define LH_MAGIC       0x4c484541u   /* "LHEA" */
#define LH_ALIGN       16u
#define LH_HDR         LH_ALIGN
#define LH_MIN         LH_ALIGN
#define LH_ALLOC_MAGIC 0xA110C8EDu
#define LH_FREE_MAGIC  0xF2EEB10Cu
/* A freed block waiting out the host's quarantine (arm_free in arm_exec.cpp).
 * Neither allocated nor on a free list, so lh_owns() refuses it: a second free
 * of it is ignored instead of being queued twice. */
#define LH_QUAR_MAGIC  0x9A7A171Eu
#define LH_SMALL_MAX   4096u                        /* exact bins up to here */
#define LH_SMALL_BINS  (LH_SMALL_MAX / LH_ALIGN + 1u)
#define LH_NBINS       (LH_SMALL_BINS + 32u)
#define LH_MAP_WORDS   ((LH_NBINS + 63u) / 64u)

/* Per-thread free cache.  bionic's allocator (jemalloc, later scudo) hands a
 * freed small block to the freeing thread's own cache and keeps it out of
 * every other thread's reach until that cache overflows; the bytes of a
 * cached block are never touched by the allocator, because the cache links
 * live in the block header, not in its payload.  A guest that writes to a
 * block just after freeing it (an integrity SDK probing the allocator does
 * exactly that) therefore damages nothing that another thread owns.  A
 * cached block keeps its header but carries LH_CACHED_MAGIC, so it is not
 * owned (a second free is ignored), never coalesced and never seen as free. */
#define LH_CACHED_MAGIC 0xCAC4ED01u
#define LH_TC_SLOTS     128u
#define LH_TC_CLASSES   (LH_SMALL_MAX / LH_ALIGN + 1u)
#define LH_TC_CAP       64u                         /* blocks per size class */
#define LH_TC_BYTES     (256u * 1024u)              /* bytes per thread */
#define LH_TC_DEAD      (~0ull)                     /* released slot */

/* Values for `owner`: 0 is free, LH_OWNER_HOST an emulator handler, and
 * anything else a guest thread's TPIDR_EL0 (unique per thread, readable
 * without a trap). */
#define LH_OWNER_HOST  1u

struct lh_tc {
  uint64_t tid;                  /* 0 empty, LH_TC_DEAD released */
  uint32_t bytes;                /* cached payload bytes */
  uint32_t pad;
  uint16_t cnt[LH_TC_CLASSES];
  uint32_t top[LH_TC_CLASSES];   /* newest cached block of the class */
};

struct lh_ctl {
  uint32_t magic;
  uint32_t size;                 /* sizeof(struct lh_ctl), checked by both */
  uint32_t state;                /* 0 unlocked, 1 locked, 2 contended */
  uint32_t pad0;
  uint64_t owner;                /* who holds it, for diagnostics and boost */
  uint32_t start;                /* first block header */
  uint32_t ptr;                  /* bump pointer, published to lock-free readers */
  uint32_t high_water;           /* highest bump ever: above it is zero */
  uint32_t limit;                /* the small-mmap arena comes down to here */
  uint64_t free_blocks;
  uint64_t malloc_calls, malloc_reused, free_calls;
  uint64_t contended;            /* lock waits, for the perf report */
  uint64_t bin_map[LH_MAP_WORDS];
  uint32_t bin[LH_NBINS];
  struct lh_tc tc[LH_TC_SLOTS];
};

struct lh_heap {
  uintptr_t mem;                 /* where offset 0 of the window is */
  struct lh_ctl *ctl;
  uint64_t tid;                  /* the thread using it; 0 bypasses its cache */
};

static inline uint32_t lh_published_top(const struct lh_ctl *c)
{
  return __atomic_load_n(&c->ptr, __ATOMIC_RELAXED);
}

static inline uint32_t lh_r32(const struct lh_heap *h, uint32_t off)
{
  uint32_t v;
  memcpy(&v, (const void *)(h->mem + off), 4);
  return v;
}

static inline void lh_w32(const struct lh_heap *h, uint32_t off, uint32_t v)
{
  memcpy((void *)(h->mem + off), &v, 4);
}

static inline uint32_t lh_align(uint32_t n)
{
  return (n + LH_ALIGN - 1u) & ~(LH_ALIGN - 1u);
}

/* A guest size_t is 64 bits and the window is 32; refuse rather than
 * truncate into a much smaller successful allocation. */
static inline bool lh_size32(uint64_t n, uint32_t *out)
{
  if (n > (uint64_t)UINT32_MAX - (LH_ALIGN - 1u) - LH_HDR) return false;
  *out = (uint32_t)n;
  return true;
}

static inline uint32_t lh_bin_of(uint32_t size)
{
  if (size <= LH_SMALL_MAX) return size / LH_ALIGN;
  uint32_t k = 31u - (uint32_t)__builtin_clz(size);
  uint32_t b = LH_SMALL_BINS + (k - 12u);
  return b < LH_NBINS ? b : LH_NBINS - 1u;
}

static inline void lh_bin_mark(struct lh_ctl *c, uint32_t b, bool used)
{
  if (used) c->bin_map[b / 64u] |= 1ull << (b % 64u);
  else      c->bin_map[b / 64u] &= ~(1ull << (b % 64u));
}

static inline uint32_t lh_bin_next(const struct lh_ctl *c, uint32_t b)
{
  for (uint32_t w = b / 64u; w < LH_MAP_WORDS; ++w) {
    uint64_t bits = c->bin_map[w];
    if (w == b / 64u) bits &= ~0ull << (b % 64u);
    if (bits) return w * 64u + (uint32_t)__builtin_ctzll(bits);
  }
  return LH_NBINS;
}

/* First use of a window: an empty heap starting right after the control
 * block.  `limit` is the top of the window (the small-mmap arena starts
 * there and grows down). */
static inline void lh_init(struct lh_heap *h, uint32_t ctl_off, uint32_t limit)
{
  struct lh_ctl *c = h->ctl;
  memset(c, 0, sizeof *c);
  c->magic = LH_MAGIC;
  c->size = sizeof *c;
  c->start = lh_align(ctl_off + (uint32_t)sizeof *c);
  c->ptr = c->start;
  c->high_water = c->start;
  c->limit = limit;
}

static inline bool lh_free_block_ok(const struct lh_heap *h, uint32_t va)
{
  const struct lh_ctl *c = h->ctl;
  if (va < c->start + LH_HDR || va >= c->ptr ||
      lh_r32(h, va - 4u) != LH_FREE_MAGIC)
    return false;
  const uint32_t size = lh_r32(h, va - LH_HDR);
  return size >= LH_MIN && !(size & (LH_ALIGN - 1u)) &&
         (uint64_t)va + size <= c->ptr &&
         lh_r32(h, va + size - 4u) == size;
}

/* Free-list links are {next,prev} in the first eight payload bytes. */
static inline bool lh_bin_unlink(struct lh_heap *h, uint32_t va, uint32_t size)
{
  struct lh_ctl *c = h->ctl;
  const uint32_t b = lh_bin_of(size);
  const uint32_t next = lh_r32(h, va);
  const uint32_t prev = lh_r32(h, va + 4u);
  if (prev) {
    if (lh_r32(h, prev) != va) return false;
    lh_w32(h, prev, next);
  } else {
    if (c->bin[b] != va) return false;
    c->bin[b] = next;
  }
  if (next) lh_w32(h, next + 4u, prev);
  if (!c->bin[b]) lh_bin_mark(c, b, false);
  if (c->free_blocks) --c->free_blocks;
  return true;
}

static inline uint32_t lh_bin_take(struct lh_heap *h, uint32_t b, uint32_t size)
{
  struct lh_ctl *c = h->ctl;
  uint32_t prev = 0;
  uint32_t va = c->bin[b];
  const int limit = (b < LH_SMALL_BINS) ? 1 : 32;
  for (int steps = 0; va && steps < limit; ++steps) {
    if (!lh_free_block_ok(h, va)) {
      /* Truncate rather than trust a chain through overwritten memory. */
      if (prev) lh_w32(h, prev, 0u);
      else {
        c->bin[b] = 0u;
        lh_bin_mark(c, b, false);
      }
      return 0;
    }
    const uint32_t blk = lh_r32(h, va - LH_HDR);
    const uint32_t next = lh_r32(h, va);
    if (blk >= size) return lh_bin_unlink(h, va, blk) ? va : 0u;
    prev = va;
    va = next;
  }
  return 0;
}

static inline void lh_bin_put(struct lh_heap *h, uint32_t va, uint32_t size)
{
  struct lh_ctl *c = h->ctl;
  const uint32_t b = lh_bin_of(size);
  const uint32_t old = c->bin[b];
  lh_w32(h, va, old);
  lh_w32(h, va + 4u, 0u);
  if (old) lh_w32(h, old + 4u, va);
  c->bin[b] = va;
  lh_bin_mark(c, b, true);
  ++c->free_blocks;
}

/* Header word +4 is the size of the physical left neighbour while that
 * neighbour is free, otherwise zero. */
static inline void lh_set_next_prev_free(struct lh_heap *h, uint32_t va,
    uint32_t size, uint32_t prev_size)
{
  const uint32_t next_hdr = va + size;
  if (next_hdr < h->ctl->ptr) lh_w32(h, next_hdr + 4u, prev_size);
}

static inline void lh_mark_allocated(struct lh_heap *h, uint32_t va, uint32_t size)
{
  lh_w32(h, va - LH_HDR, size);
  lh_w32(h, va - 4u, LH_ALLOC_MAGIC);
  lh_set_next_prev_free(h, va, size, 0u);
}

static inline void lh_mark_free(struct lh_heap *h, uint32_t va, uint32_t size)
{
  lh_w32(h, va - LH_HDR, size);
  lh_w32(h, va - 4u, LH_FREE_MAGIC);
  lh_w32(h, va + size - 4u, size);
  lh_set_next_prev_free(h, va, size, size);
}

static inline void lh_release(struct lh_heap *h, uint32_t va, uint32_t size)
{
  struct lh_ctl *c = h->ctl;
  uint32_t hdr = va - LH_HDR;

  if (hdr > c->start) {
    const uint32_t left_size = lh_r32(h, hdr + 4u);
    if (left_size >= LH_MIN && !(left_size & (LH_ALIGN - 1u)) &&
        left_size <= hdr - (c->start + LH_HDR)) {
      const uint32_t left = hdr - left_size;
      if (lh_free_block_ok(h, left) && lh_bin_unlink(h, left, left_size)) {
        va = left;
        size += LH_HDR + left_size;
        hdr = va - LH_HDR;
      }
    }
  }

  const uint32_t right_hdr = va + size;
  if ((uint64_t)right_hdr + LH_HDR < c->ptr) {
    const uint32_t right = right_hdr + LH_HDR;
    if (lh_free_block_ok(h, right)) {
      const uint32_t right_size = lh_r32(h, right - LH_HDR);
      if (lh_bin_unlink(h, right, right_size))
        size += LH_HDR + right_size;
    }
  }

  lh_mark_free(h, va, size);
  if ((uint64_t)va + size == c->ptr)
    __atomic_store_n(&c->ptr, hdr, __ATOMIC_RELAXED);
  else lh_bin_put(h, va, size);
}


/* The calling thread's cache slot: open addressing on the thread id, the
 * table living in the control block so the guest's own malloc and the
 * emulator's share it.  Without a free slot the thread simply bypasses the
 * cache. */
static inline struct lh_tc *lh_tc_slot(struct lh_heap *h, bool create)
{
  if (!h->tid) return 0;
  struct lh_ctl *c = h->ctl;
  struct lh_tc *spare = 0;
  uint32_t i = (uint32_t)((h->tid * 0x9E3779B97F4A7C15ull) >> 57);
  for (uint32_t n = 0; n < LH_TC_SLOTS; ++n, i = (i + 1u) & (LH_TC_SLOTS - 1u)) {
    struct lh_tc *t = &c->tc[i];
    const uint64_t tid = __atomic_load_n(&t->tid, __ATOMIC_ACQUIRE);
    if (tid == h->tid) return t;
    if (tid == LH_TC_DEAD) {
      if (!spare) spare = t;
      continue;
    }
    if (tid == 0) {
      if (!spare) spare = t;
      break;
    }
  }
  if (!create || !spare) return 0;
  /* Keep a reclaimed slot marked dead until its cache is initialized.
   * A lock-free lookup probing past the slot must never see a false empty. */
  spare->bytes = 0;
  memset(spare->cnt, 0, sizeof spare->cnt);
  memset(spare->top, 0, sizeof spare->top);
  __atomic_store_n(&spare->tid, h->tid, __ATOMIC_RELEASE);
  return spare;
}

/* The newest cached block of exactly this size, if its address meets the
 * requested alignment. A miss leaves the block available for normal malloc. */
static inline uint32_t lh_tc_take(struct lh_heap *h, uint32_t size, uint32_t align_mask)
{
  struct lh_tc *t = lh_tc_slot(h, false);
  const uint32_t k = size / LH_ALIGN;
  if (!t || !t->cnt[k]) return 0;
  const uint32_t va = t->top[k];
  if (va & align_mask) return 0;
  if (va < h->ctl->start + LH_HDR || va >= lh_published_top(h->ctl) ||
      lh_r32(h, va - 4u) != LH_CACHED_MAGIC || lh_r32(h, va - LH_HDR) != size) {
    const uint32_t lost = (uint32_t)t->cnt[k] * size;
    t->bytes = t->bytes > lost ? t->bytes - lost : 0u;
    t->cnt[k] = 0;
    t->top[k] = 0;
    return 0;
  }
  t->top[k] = lh_r32(h, va - LH_HDR + 8u);
  --t->cnt[k];
  t->bytes -= size;
  lh_w32(h, va - 4u, LH_ALLOC_MAGIC);
  return va;
}

static inline bool lh_tc_put(struct lh_heap *h, uint32_t va, uint32_t size, bool create)
{
  if (size > LH_SMALL_MAX) return false;
  struct lh_tc *t = lh_tc_slot(h, create);
  const uint32_t k = size / LH_ALIGN;
  if (!t || t->cnt[k] >= LH_TC_CAP || t->bytes + size > LH_TC_BYTES) return false;
  lh_w32(h, va - LH_HDR + 8u, t->top[k]);
  lh_w32(h, va - 4u, LH_CACHED_MAGIC);
  t->top[k] = va;
  ++t->cnt[k];
  t->bytes += size;
  return true;
}

/* A thread is gone: its cached blocks return to the shared heap. */
static inline void lh_tc_drop(struct lh_heap *h)
{
  struct lh_tc *t = lh_tc_slot(h, false);
  if (!t) return;
  for (uint32_t k = 1; k < LH_TC_CLASSES; ++k) {
    while (t->cnt[k]) {
      const uint32_t va = t->top[k];
      if (va < h->ctl->start + LH_HDR || va >= h->ctl->ptr ||
          lh_r32(h, va - 4u) != LH_CACHED_MAGIC) break;
      t->top[k] = lh_r32(h, va - LH_HDR + 8u);
      --t->cnt[k];
      lh_release(h, va, lh_r32(h, va - LH_HDR));
    }
  }
  __atomic_store_n(&t->tid, LH_TC_DEAD, __ATOMIC_RELEASE);
}

/* Allocate a rounded size after the caller has checked the thread cache. */
static inline uint32_t lh_malloc_shared(struct lh_heap *h, uint32_t size, bool *zeroed)
{
  struct lh_ctl *c = h->ctl;
  if (zeroed) *zeroed = false;
  ++c->malloc_calls;

  for (uint32_t b = lh_bin_next(c, lh_bin_of(size)); b < LH_NBINS;
       b = lh_bin_next(c, b + 1u)) {
    uint32_t va = lh_bin_take(h, b, size);
    if (!va) continue;
    const uint32_t blk = lh_r32(h, va - LH_HDR);
    ++c->malloc_reused;
    if (blk >= size + LH_HDR + LH_MIN) {
      uint32_t rem_hdr = va + size;
      uint32_t rem_payload = rem_hdr + LH_HDR;
      uint32_t rem_size = blk - size - LH_HDR;
      lh_w32(h, rem_hdr + 4u, 0u);
      lh_mark_free(h, rem_payload, rem_size);
      lh_bin_put(h, rem_payload, rem_size);
      lh_mark_allocated(h, va, size);
    } else {
      lh_mark_allocated(h, va, blk);
    }
    return va;
  }

  if ((uint64_t)c->ptr + LH_HDR + size > c->limit) return 0;   /* OOM */
  uint32_t hdr = c->ptr;
  uint32_t va = hdr + LH_HDR;
  lh_w32(h, hdr + 4u, 0u);
  lh_w32(h, hdr, size);
  lh_w32(h, hdr + LH_HDR - 4u, LH_ALLOC_MAGIC);
  __atomic_store_n(&c->ptr, va + size, __ATOMIC_RELAXED);
  const bool never_used = va >= c->high_water;
  if (va + size > c->high_water) c->high_water = va + size;
  if (zeroed) *zeroed = never_used;
  return va;
}

/* `zeroed` reports memory that has never been handed out before. */
static inline uint32_t lh_malloc(struct lh_heap *h, uint32_t size, bool *zeroed)
{
  size = lh_align(size ? size : 1u);
  if (size <= LH_SMALL_MAX) {
    const uint32_t cached = lh_tc_take(h, size, 0);
    if (cached) {
      ++h->ctl->malloc_calls;
      ++h->ctl->malloc_reused;
      if (zeroed) *zeroed = false;
      return cached;
    }
  }
  return lh_malloc_shared(h, size, zeroed);
}

static inline bool lh_owns(const struct lh_heap *h, uint32_t va)
{
  const struct lh_ctl *c = h->ctl;
  return va >= c->start + LH_HDR && va < lh_published_top(c) &&
         lh_r32(h, va - 4u) == LH_ALLOC_MAGIC;
}

static inline void lh_free(struct lh_heap *h, uint32_t va)
{
  struct lh_ctl *c = h->ctl;
  if (!va || !lh_owns(h, va)) return;              /* foreign / double free */
  const uint32_t size = lh_r32(h, va - LH_HDR);
  if (size < LH_MIN || (size & (LH_ALIGN - 1u)) ||
      (uint64_t)va + size > c->ptr) return;        /* corrupt */
  ++c->free_calls;
  if (lh_tc_put(h, va, size, true)) return;
  lh_release(h, va, size);
}

static inline void lh_trim(struct lh_heap *h, uint32_t va, uint32_t blk, uint32_t want)
{
  if (blk < want + LH_HDR + LH_MIN) return;
  const uint32_t rem_hdr = va + want;
  const uint32_t rem_size = blk - want - LH_HDR;
  lh_w32(h, rem_hdr + 4u, 0u);
  lh_mark_allocated(h, va, want);
  lh_release(h, rem_hdr + LH_HDR, rem_size);
}

/* 0 with *foreign set: a pointer this heap never returned. */
static inline uint32_t lh_realloc(struct lh_heap *h, uint32_t va, uint32_t newsize,
                                  bool *foreign)
{
  struct lh_ctl *c = h->ctl;
  if (foreign) *foreign = false;
  if (!va) return lh_malloc(h, newsize, NULL);
  if (newsize == 0) {
    lh_free(h, va);
    return 0;
  }
  if (!lh_owns(h, va)) {
    if (foreign) *foreign = true;
    return 0;
  }
  const uint32_t blk = lh_r32(h, va - LH_HDR);
  const uint32_t want = lh_align(newsize);
  if (want <= blk) {
    lh_trim(h, va, blk, want);
    return va;
  }
  if ((uint64_t)va + blk == c->ptr && (uint64_t)va + want <= c->limit) {
    lh_w32(h, va - LH_HDR, want);
    __atomic_store_n(&c->ptr, va + want, __ATOMIC_RELAXED);
    if (va + want > c->high_water) c->high_water = va + want;
    return va;
  }
  const uint32_t right_hdr = va + blk;
  if ((uint64_t)right_hdr + LH_HDR < c->ptr) {
    const uint32_t right = right_hdr + LH_HDR;
    if (lh_free_block_ok(h, right)) {
      const uint32_t right_size = lh_r32(h, right - LH_HDR);
      const uint32_t combined = blk + LH_HDR + right_size;
      if (combined >= want && lh_bin_unlink(h, right, right_size)) {
        lh_mark_allocated(h, va, combined);
        lh_trim(h, va, combined, want);
        return va;
      }
    }
  }
  uint32_t n = lh_malloc(h, want, NULL);
  if (n) {
    memmove((void *)(h->mem + n), (const void *)(h->mem + va), blk);
    lh_free(h, va);
  }
  return n;
}

static inline uint32_t lh_memalign(struct lh_heap *h, uint32_t align, uint32_t size)
{
  if (align <= LH_HDR || (align & (align - 1u))) return lh_malloc(h, size, NULL);
  if (size == 0) size = 1;
  size = lh_align(size);
  if ((uint64_t)size + align + LH_HDR + LH_HDR + LH_MIN > UINT32_MAX) return 0;
  const uint32_t raw = lh_malloc(h, size + align + LH_HDR + LH_MIN, NULL);
  if (!raw) return 0;
  const uint32_t blk = lh_r32(h, raw - LH_HDR);
  if (!(raw & (align - 1u))) {
    lh_trim(h, raw, blk, size);
    return raw;
  }
  const uint32_t payload =
    (raw + LH_HDR + LH_MIN + align - 1u) & ~(align - 1u);
  const uint32_t prefix = payload - LH_HDR - raw;
  lh_w32(h, payload - LH_HDR, blk - prefix - LH_HDR);
  lh_w32(h, payload - LH_HDR + 4u, 0u);
  lh_w32(h, payload - 4u, LH_ALLOC_MAGIC);
  lh_release(h, raw, prefix);
  lh_trim(h, payload, lh_r32(h, payload - LH_HDR), size);
  return payload;
}

/* bionic memalign accepts arbitrary alignments and rounds up to a power of
 * two.  A value above 2^31 cannot be rounded within the 32-bit guest heap. */
static inline bool lh_memalign_alignment(uint32_t align, uint32_t *rounded)
{
  if (align <= 1u) {
    *rounded = 1u;
    return true;
  }
  if (align > 0x80000000u) return false;
  uint32_t value = 1u;
  while (value < align) value <<= 1;
  *rounded = value;
  return true;
}

static inline uint32_t lh_usable_size(const struct lh_heap *h, uint32_t va)
{
  return lh_owns(h, va) ? lh_r32(h, va - LH_HDR) : 0u;
}

/* Carve `len` off the top of the window for the small-mmap arena, never
 * below what malloc has bumped to.  Returns the new top, or 0. */
static inline uint32_t lh_take_top(struct lh_heap *h, uint32_t len, uint32_t align_mask)
{
  struct lh_ctl *c = h->ctl;
  if (len > c->limit) return 0;
  const uint32_t next = (c->limit - len) & ~align_mask;
  if (next < c->ptr || next >= c->limit) return 0;
  c->limit = next;
  return next;
}

/* Android/Linux fixed clocks with no nanosleep operation must fail before
 * accessing rqtp. Clock 10 is unused. Keep these ABI errors independent of
 * host errno values; both the guest provider and host dispatcher use this. */
static inline int lunaria_sleep_clock_error(int clockid)
{
  if (clockid == 4 || clockid == 5 || clockid == 6)
    return 95; /* EOPNOTSUPP: RAW and the two COARSE clocks */
  if (clockid == 10 || clockid >= 12)
    return 22; /* EINVAL: no such Android clock */
  return 0;
}

/*
 * The GL entry points the guest queues instead of trapping for.
 *
 * Each is a void call that only sets state of the calling thread's context
 * (a binding, a uniform, a viewport, an enable bit) and takes integers or a
 * small array.  The guest appends the call to its thread's ring (guest.c) and
 * the emulator replays the ring, in order, ahead of the thread's next call into
 * the host -- any call at all, so a draw, a query or a buffer upload always sees
 * every earlier state change, exactly as if each had trapped.  Calls that
 * return a value, read or write client memory beyond a copied array, draw, or
 * touch objects other contexts can see are not here: they stay traps.
 *
 * This file is read by both sides and fixes the order of lunaria_glq_ids[]:
 * the emulator writes each entry's SVC number there at load, the guest indexes
 * it.  Integer arguments only (a float would travel in a vector register).
 */

/* X(name, number of integer arguments) */
#define LUN_GLQ_PLAIN(X) \
  X(glBindBuffer, 2) X(glBindTexture, 2) X(glActiveTexture, 1) X(glUseProgram, 1) \
  X(glBindSampler, 2) X(glEnableVertexAttribArray, 1) X(glDisableVertexAttribArray, 1) \
  X(glVertexAttribDivisor, 2) X(glVertexAttribPointer, 6) X(glScissor, 4) X(glViewport, 4) \
  X(glEnable, 1) X(glDisable, 1) X(glBlendFunc, 2) X(glBlendFuncSeparate, 4) X(glDepthMask, 1) \
  X(glColorMask, 4) X(glCullFace, 1) X(glFrontFace, 1) X(glDepthFunc, 1) X(glStencilFunc, 3) \
  X(glStencilOp, 3) X(glStencilMask, 1) X(glBindFramebuffer, 2) X(glBindRenderbuffer, 2) \
  X(glBindVertexArray, 1) X(glPixelStorei, 2) X(glTexParameteri, 3) X(glSamplerParameteri, 3) \
  X(glUniform1i, 2) X(glBlendEquation, 1) X(glBindBufferBase, 3) X(glBindBufferRange, 5) \
  X(glStencilOpSeparate, 4) X(glStencilFuncSeparate, 4) X(glStencilMaskSeparate, 2) \
  X(glBlendEquationSeparate, 2)

/* X(name, index of the pointer argument, index of the element count, bytes per element) */
#define LUN_GLQ_ARRAY(X) \
  X(glUniform4fv, 2, 1, 16) X(glUniform4iv, 2, 1, 16) X(glUniform4uiv, 2, 1, 16) \
  X(glUniform1fv, 2, 1, 4) X(glUniform2fv, 2, 1, 8) X(glUniform3fv, 2, 1, 12) \
  X(glUniformMatrix4fv, 3, 1, 64)

/* The ring: two header words (words used, busy flag), then entries of
 * {svc number | data bytes << 32, a0..a5, data padded to 8 bytes}. */
#define LUN_GLQ_RING_BYTES 262144u
#define LUN_GLQ_SLOT 3                 /* TLS_SLOT_OPENGL of bionic's thread block */
#define LUN_GLQ_MAX_DATA 2048u

#ifndef LUNARIA_GUEST_SHARED
/* ---- guest-only: the libc entry points --------------------------------- */

/* Filled in by the emulator when it maps this library (arm64 loader). */
__attribute__((visibility("default"))) struct lh_ctl *lunaria_heap_ctl = 0;
__attribute__((visibility("default"))) uintptr_t lunaria_heap_mem = 0;

extern int *__errno(void);

#define ENOMEM 12
#define EINVAL 22

static inline uint64_t self_owner(void)
{
  return (uint64_t)(uintptr_t)__builtin_thread_pointer();
}

/* futex(addr, op, val, NULL): the kernel's own entry, as bionic calls it. */
long lunaria_raw_futex(uint32_t *addr, long op, uint32_t val);
__asm__(".text\n"
        ".p2align 2\n"
        ".type lunaria_raw_futex, %function\n"
        "lunaria_raw_futex:\n"
        "  mov x3, #0\n"
        "  mov x8, #98\n"
        "  svc #0\n"
        "  ret\n");
#define raw_futex lunaria_raw_futex

#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129

/* FUTEX_WAKE for a word the caller has just changed.  The emulator keeps one
 * counter per hash bucket of the futex words somebody is (or is about to be)
 * waiting on, in a page the guest can read (FUTEX_TAB_VA in arm_exec.cpp).  A
 * zero means that no thread can be asleep on the word, and the answer to the
 * wake is already known: no system call, no trip out of the JIT.  The waiter
 * is counted before it compares the word and the waker reads the counter after
 * it changed the word, with a full fence between, so one of the two always
 * sees the other.  A non-zero counter only says "maybe": the real call
 * decides. */
/* Guest addresses of the emulator's own pages carry the identity window's base
 * (A64_GUEST_BASE in arm.h) in front of the offset FUTEX_TAB_VA names.  The window sits inside the
 * 39 bits of user address space an Android arm64 kernel gives a process, so the base is ten hex
 * digits: keep this in step with arm.h. */
#ifndef LUNARIA_GUEST_BASE
/* This DSO is mapped inside its VM's aligned image window. */
#define LUNARIA_GUEST_BASE ((uintptr_t)&raw_futex_wake & ~0xffffffffull)
#endif
#define LUNARIA_FUTEX_TAB ((const volatile uint32_t *)(LUNARIA_GUEST_BASE + 0x0E310000ull))
#define LUNARIA_FUTEX_TAB_N 4096u
static inline long raw_futex_wake(uint32_t *addr, uint32_t n)
{
#ifndef LUNARIA_FUTEX_NO_ELIDE
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (LUNARIA_FUTEX_TAB[((uintptr_t)addr >> 2) & (LUNARIA_FUTEX_TAB_N - 1u)] == 0u)
    return 0;
#endif
  return raw_futex(addr, FUTEX_WAKE_PRIVATE, n);
}

/* bionic's normal mutex: fast path one compare-and-swap, a waiter sleeps in
 * the kernel until the holder's unlock wakes it. */
static inline void heap_lock(struct lh_ctl *c)
{
  uint32_t expected = 0;
  if (!__builtin_expect(__atomic_compare_exchange_n(&c->state, &expected, 1u,
                        0, 5, 5), 1)) {
    ++c->contended;              /* racy statistic, never read for control */
    /* The holder of this lock is inside an allocation: a few hundred
     * nanoseconds.  Sleeping costs a futex wait here and a futex wake in the
     * holder's unlock - two trips out of the JIT and through the scheduler,
     * each many times longer than the hold - and marking the word contended
     * makes the *next* unlock pay the wake as well.  Every threaded allocator
     * (jemalloc, scudo, glibc's adaptive mutex) spins for a short while first
     * for that reason; bionic's pthread_mutex does not only because a kernel
     * futex is cheap.  Guest threads run on separate host cores, so the spin
     * sees the holder finish; if the holder was descheduled the spin is a
     * bounded loss and the futex path below takes over. */
    for (unsigned spin = 0; spin < 512u; ++spin) {
      if (__atomic_load_n(&c->state, 0) == 0u) {
        expected = 0;
        if (__atomic_compare_exchange_n(&c->state, &expected, 1u, 0, 5, 5))
          goto locked;
      }
#if defined(__aarch64__) || defined(__arm__)
      __asm__ volatile("yield" ::: "memory");
#endif
    }
    while (__atomic_exchange_n(&c->state, 2u, 5) != 0u)
      raw_futex(&c->state, FUTEX_WAIT_PRIVATE, 2u);
  }
locked:
  c->owner = self_owner();
}

static inline void heap_unlock(struct lh_ctl *c)
{
  c->owner = 0;
  if (__atomic_exchange_n(&c->state, 0u, 5) == 2u)
    raw_futex_wake(&c->state, 1u);
}

static inline int heap_get(struct lh_heap *h)
{
  h->ctl = lunaria_heap_ctl;
  h->mem = lunaria_heap_mem;
  h->tid = self_owner();
  return h->ctl != 0;
}

static inline void *to_ptr(const struct lh_heap *h, uint32_t off)
{
  return off ? (void *)(h->mem + off) : (void *)0;
}

/* The window offset of a guest pointer, or 0 when it is not in the window. */
static inline uint32_t to_off(const struct lh_heap *h, void *p)
{
  const uintptr_t v = (uintptr_t)p;
  if (!p || v < h->mem || v - h->mem >= 0x100000000ull) return 0;
  return (uint32_t)(v - h->mem);
}

static void set_errno(int e)
{
  int *p = __errno();
  if (p) *p = e;
}

static __attribute__((always_inline)) inline uint32_t
guest_heap_alloc(struct lh_heap *h, uint32_t size, bool *zeroed)
{
  if (size <= LH_SMALL_MAX) {
    const uint32_t cached = lh_tc_take(h, size, 0);
    if (cached) {
      if (zeroed) *zeroed = false;
      return cached;
    }
  }
  heap_lock(h->ctl);
  const uint32_t off = lh_malloc_shared(h, size, zeroed);
  heap_unlock(h->ctl);
  return off;
}

__attribute__((visibility("default")))
void *malloc(size_t n)
{
  struct lh_heap h;
  uint32_t size;
  if (!heap_get(&h) || !lh_size32(n, &size)) {
    set_errno(ENOMEM);
    return 0;
  }
  const uint32_t off = guest_heap_alloc(&h, lh_align(size ? size : 1u), NULL);
  if (!off) set_errno(ENOMEM);
  return to_ptr(&h, off);
}

__attribute__((visibility("default")))
void free(void *p)
{
  struct lh_heap h;
  if (!p || !heap_get(&h)) return;
  const uint32_t off = to_off(&h, p);
  if (!off) return;
  /* The mirror of malloc's lock-free pop: a small block goes onto this thread's cache with the
   * same checks lh_free makes, and only a full cache or a thread without a slot takes the lock. */
  if (lh_owns(&h, off)) {
    const uint32_t size = lh_r32(&h, off - LH_HDR);
    if (size >= LH_MIN && !(size & (LH_ALIGN - 1u)) &&
        (uint64_t)off + size <= lh_published_top(h.ctl) &&
        lh_tc_put(&h, off, size, false))
      return;
  }
  heap_lock(h.ctl);
  lh_free(&h, off);
  heap_unlock(h.ctl);
}

__attribute__((visibility("default")))
void *calloc(size_t count, size_t n)
{
  struct lh_heap h;
  uint32_t size;
  if (n && count > (size_t)-1 / n) {
    set_errno(ENOMEM);
    return 0;
  }
  if (!heap_get(&h) || !lh_size32((uint64_t)count * n, &size)) {
    set_errno(ENOMEM);
    return 0;
  }
  bool zeroed = false;
  const uint32_t off = guest_heap_alloc(&h, lh_align(size ? size : 1u), &zeroed);
  if (!off) {
    set_errno(ENOMEM);
    return 0;
  }
  if (!zeroed) memset(to_ptr(&h, off), 0, size);
  return to_ptr(&h, off);
}

__attribute__((visibility("default")))
void *realloc(void *p, size_t n)
{
  struct lh_heap h;
  uint32_t size;
  if (!heap_get(&h)) return 0;
  if (!p) return malloc(n);
  if (!lh_size32(n, &size)) {
    set_errno(ENOMEM);
    return 0;
  }
  const uint32_t off = to_off(&h, p);
  if (!off) return 0;
  bool foreign = false;
  heap_lock(h.ctl);
  const uint32_t r = lh_realloc(&h, off, size, &foreign);
  heap_unlock(h.ctl);
  if (!r && n) set_errno(ENOMEM);
  return to_ptr(&h, r);
}

__attribute__((visibility("default")))
void *memalign(size_t align, size_t n)
{
  struct lh_heap h;
  uint32_t a, size;
  if (!heap_get(&h) || !lh_size32(align, &a) || !lh_size32(n, &size)) {
    set_errno(ENOMEM);
    return 0;
  }
  uint32_t off;
  if (a <= LH_ALIGN) {
    off = guest_heap_alloc(&h, lh_align(size ? size : 1u), NULL);
  } else {
    if (!lh_memalign_alignment(a, &a)) {
      set_errno(ENOMEM);
      return 0;
    }
    if (size <= LH_SMALL_MAX) {
      const uint32_t hit = lh_tc_take(&h, lh_align(size ? size : 1u), a - 1u);
      if (hit) return to_ptr(&h, hit);
    }
    heap_lock(h.ctl);
    off = lh_memalign(&h, a, size);
    heap_unlock(h.ctl);
  }
  if (!off) set_errno(ENOMEM);
  return to_ptr(&h, off);
}

__attribute__((visibility("default")))
int posix_memalign(void **out, size_t align, size_t n)
{
  if (!out || !align || (align & (align - 1u)) || align % sizeof(void *))
    return EINVAL;
  void *p = memalign(align, n);
  if (!p) return ENOMEM;
  *out = p;
  return 0;
}

__attribute__((visibility("default")))
void *aligned_alloc(size_t align, size_t n)
{
  if (!align || (align & (align - 1u))) {
    set_errno(EINVAL);
    return 0;
  }
  return memalign(align, n);
}

__attribute__((visibility("default")))
void *valloc(size_t n)
{
  return memalign(4096u, n);
}

__attribute__((visibility("default")))
void *pvalloc(size_t n)
{
  return memalign(4096u, (n + 4095u) & ~(size_t)4095u);
}

__attribute__((visibility("default")))
size_t malloc_usable_size(const void *p)
{
  struct lh_heap h;
  if (!p || !heap_get(&h)) return 0;
  const uint32_t off = to_off(&h, (void *)(uintptr_t)p);
  if (!off) return 0;
  /* A live allocation owns these header words until free or realloc.
   * Coalescing adjacent blocks only updates the separate left-size word. */
  return lh_usable_size(&h, off);
}


/* ---- condition variables ------------------------------------------------
 *
 * bionic's own algorithm, run as guest code for the same reason malloc above
 * is: on a device pthread_cond_signal is a handful of instructions and at most
 * one futex(2); answering it with a trap made every notify leave the JIT.
 *
 * The object is the guest's memory and the protocol is Android's:
 *
 *   +0  state    flags in the low two bits, a wake generation above them
 *   +4  waiters  how many threads are inside a wait
 *
 * The generation counter is what makes the wait race-free without a waiter
 * list.  A waiter reads the state *before* it unlocks the mutex and asks the
 * kernel to sleep only while the word still holds that value; a signal bumps
 * the counter before it wakes anyone.  A signal that lands in the window
 * between the unlock and the sleep therefore cannot be lost — the sleep is
 * refused with EAGAIN because the word has already moved.  Nothing has to
 * remember the event, and no wake can be delivered to a thread that was not
 * waiting for it.
 *
 * `waiters` is the one addition to bionic's layout, in space its
 * pthread_cond_t reserves and nothing else uses.  bionic issues the wake
 * syscall unconditionally; here a syscall is a JIT exit, so a signal with no
 * waiter is answered without one.  The generation is still bumped first, so
 * a waiter that raced the count away from zero sees the state move and does
 * not sleep.
 *
 * The mutex is taken and dropped through pthread_mutex_lock/unlock, which are
 * the guest's own — the wait must leave and re-enter the lock by exactly the
 * protocol the rest of the program uses, and POSIX requires the call to
 * return holding it, timeout or not.
 */
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

/* {0,0} is success and is not a sleep.  Answering it with a syscall made a
 * poll leave the JIT tens of thousands of times a second.  A positive
 * request still enters the kernel so the thread is parked. */
long lunaria_raw_nanosleep(const struct timespec *req, struct timespec *rem);
long lunaria_raw_clock_nanosleep(clockid_t clockid, int flags,
                                 const struct timespec *req,
                                 struct timespec *rem);
__asm__(".text\n"
        ".p2align 2\n"
        ".type lunaria_raw_nanosleep, %function\n"
        "lunaria_raw_nanosleep:\n"
        "  mov x8, #101\n"
        "  svc #0\n"
        "  ret\n"
        ".type lunaria_raw_clock_nanosleep, %function\n"
        "lunaria_raw_clock_nanosleep:\n"
        "  mov x8, #115\n"
        "  svc #0\n"
        "  ret\n");

static int timespec_ok(const struct timespec *t)
{
  return t->tv_sec >= 0 && t->tv_nsec >= 0 && t->tv_nsec < 1000000000L;
}

__attribute__((visibility("default")))
int nanosleep(const struct timespec *req, struct timespec *rem)
{
  long rc;
  if (!req) {
    set_errno(EFAULT);
    return -1;
  }
  if (!timespec_ok(req)) {
    set_errno(EINVAL);
    return -1;
  }
  if (req->tv_sec == 0 && req->tv_nsec == 0) return 0;
  rc = lunaria_raw_nanosleep(req, rem);
  if (rc < 0) {
    set_errno((int)-rc);
    return -1;
  }
  return 0;
}

/* Returns the error number itself.  TIMER_ABSTIME is 1.  An absolute time
 * of zero is already in the past; the kernel answers that. */
__attribute__((visibility("default")))
int clock_nanosleep(clockid_t clockid, int flags, const struct timespec *req,
                    struct timespec *rem)
{
  long rc;
  const int clock_error = lunaria_sleep_clock_error((int)clockid);
  if (clock_error) return clock_error;
  if (!req) return EFAULT;
  if (!timespec_ok(req)) return EINVAL;
  if ((clockid == CLOCK_REALTIME || clockid == CLOCK_MONOTONIC ||
       clockid == CLOCK_BOOTTIME) && (flags & TIMER_ABSTIME) == 0 &&
      req->tv_sec == 0 && req->tv_nsec == 0)
    return 0;
  /* Like bionic's ErrnoRestorer: a delivered signal handler may change
   * errno while the raw wait is suspended. Restore the caller's value. */
  int *error_slot = __errno();
  const int saved_errno = error_slot ? *error_slot : 0;
  rc = lunaria_raw_clock_nanosleep(clockid, flags, req, rem);
  if (error_slot) *error_slot = saved_errno;
  return rc < 0 ? (int)-rc : 0;
}

#define COND_SHARED_MASK   0x0001u
#define COND_CLOCK_MASK    0x0002u   /* set: CLOCK_MONOTONIC */
#define COND_COUNTER_STEP  0x0004u
#define COND_FLAGS_MASK    (COND_SHARED_MASK | COND_CLOCK_MASK)

#define FUTEX_WAIT_BITSET_PRIVATE  (9 | 128)
#define FUTEX_CLOCK_REALTIME       256
#define FUTEX_BITSET_MATCH_ANY     0xffffffffu
#define COND_DESTROYED             0xdeadc04du

struct lunaria_cond {
  uint32_t state;
  uint32_t waiters;
};

/* futex(addr, op, val, timeout, uaddr2, val3) — the six-argument form the
 * timed waits need.  The three-argument raw_futex above cannot express an
 * absolute deadline. */
long lunaria_raw_futex6(volatile uint32_t *addr, long op, uint32_t val,
                        const struct timespec *timeout, void *uaddr2,
                        uint32_t val3);
__asm__(".text\n"
        ".p2align 2\n"
        ".type lunaria_raw_futex6, %function\n"
        "lunaria_raw_futex6:\n"
        "  mov x8, #98\n"
        "  svc #0\n"
        "  ret\n");

static inline struct lunaria_cond *cond_of(pthread_cond_t *c)
{
  return (struct lunaria_cond *)(void *)c;
}

/* One wake generation.  The flags live in the low two bits and the step is 4,
 * so the add never disturbs them. */
static inline void cond_bump(struct lunaria_cond *c)
{
  __atomic_fetch_add(&c->state, COND_COUNTER_STEP, __ATOMIC_SEQ_CST);
}

static int cond_wake(struct lunaria_cond *c, uint32_t n)
{
  /* Order matters: the generation moves before the count is read.  A waiter
   * that has already sampled the state but has not yet counted itself in
   * therefore finds the word changed and refuses to sleep. */
  cond_bump(c);
  if (__atomic_load_n(&c->waiters, __ATOMIC_SEQ_CST) != 0u)
    raw_futex_wake(&c->state, n);
  return 0;
}

static int cond_wait_common(pthread_cond_t *cv, pthread_mutex_t *m,
                            const struct timespec *abstime, int clock)
{
  struct lunaria_cond *c = cond_of(cv);
  if (abstime && (abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000L))
    return EINVAL;
  /* Sampled under the mutex, exactly as the predicate the caller just tested
   * was: everything the wait is racing against has to happen after this. */
  const uint32_t seq = __atomic_load_n(&c->state, __ATOMIC_RELAXED);
  __atomic_fetch_add(&c->waiters, 1u, __ATOMIC_SEQ_CST);
  pthread_mutex_unlock(m);
  const long op = FUTEX_WAIT_BITSET_PRIVATE |
                  (clock == CLOCK_REALTIME ? FUTEX_CLOCK_REALTIME : 0);
  const long rc = lunaria_raw_futex6(&c->state, op, seq, abstime, 0,
                                     FUTEX_BITSET_MATCH_ANY);
  __atomic_fetch_sub(&c->waiters, 1u, __ATOMIC_SEQ_CST);
  /* POSIX: the call returns with the mutex held, however it ended. */
  pthread_mutex_lock(m);
  return rc == -ETIMEDOUT ? ETIMEDOUT : 0;
}

__attribute__((visibility("default")))
int pthread_condattr_init(pthread_condattr_t *attr)
{
  if (!attr) return EINVAL;
  *(uint32_t *)(void *)attr = 0u;
  return 0;
}

__attribute__((visibility("default")))
int pthread_condattr_destroy(pthread_condattr_t *attr)
{
  if (!attr) return EINVAL;
  *(uint32_t *)(void *)attr = COND_DESTROYED;
  return 0;
}

__attribute__((visibility("default")))
int pthread_condattr_setclock(pthread_condattr_t *attr, clockid_t clock)
{
  if (!attr) return EINVAL;
  if (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) return EINVAL;
  uint32_t *p = (uint32_t *)(void *)attr;
  *p = (*p & ~COND_CLOCK_MASK) |
       (clock == CLOCK_MONOTONIC ? COND_CLOCK_MASK : 0u);
  return 0;
}

__attribute__((visibility("default")))
int pthread_condattr_getclock(const pthread_condattr_t *attr, clockid_t *clock)
{
  if (!attr || !clock) return EINVAL;
  const uint32_t v = *(const uint32_t *)(const void *)attr;
  *clock = (v & COND_CLOCK_MASK) ? CLOCK_MONOTONIC : CLOCK_REALTIME;
  return 0;
}

__attribute__((visibility("default")))
int pthread_condattr_setpshared(pthread_condattr_t *attr, int pshared)
{
  if (!attr) return EINVAL;
  uint32_t *p = (uint32_t *)(void *)attr;
  *p = (*p & ~COND_SHARED_MASK) | (pshared ? COND_SHARED_MASK : 0u);
  return 0;
}

__attribute__((visibility("default")))
int pthread_condattr_getpshared(const pthread_condattr_t *attr, int *pshared)
{
  if (!attr || !pshared) return EINVAL;
  *pshared = (*(const uint32_t *)(const void *)attr & COND_SHARED_MASK) ? 1 : 0;
  return 0;
}

__attribute__((visibility("default")))
int pthread_cond_init(pthread_cond_t *cv, const pthread_condattr_t *attr)
{
  if (!cv) return EINVAL;
  struct lunaria_cond *c = cond_of(cv);
  const uint32_t flags =
    attr ? (*(const uint32_t *)(const void *)attr & COND_FLAGS_MASK) : 0u;
  __atomic_store_n(&c->waiters, 0u, __ATOMIC_RELAXED);
  __atomic_store_n(&c->state, flags, __ATOMIC_SEQ_CST);
  return 0;
}

__attribute__((visibility("default")))
int pthread_cond_destroy(pthread_cond_t *cv)
{
  if (!cv) return EINVAL;
  __atomic_store_n(&cond_of(cv)->state, COND_DESTROYED, __ATOMIC_SEQ_CST);
  return 0;
}

__attribute__((visibility("default")))
int pthread_cond_signal(pthread_cond_t *cv)
{
  if (!cv) return EINVAL;
  return cond_wake(cond_of(cv), 1u);
}

__attribute__((visibility("default")))
int pthread_cond_broadcast(pthread_cond_t *cv)
{
  if (!cv) return EINVAL;
  return cond_wake(cond_of(cv), 0x7fffffffu);
}

__attribute__((visibility("default")))
int pthread_cond_wait(pthread_cond_t *cv, pthread_mutex_t *m)
{
  if (!cv || !m) return EINVAL;
  return cond_wait_common(cv, m, 0, CLOCK_MONOTONIC);
}

__attribute__((visibility("default")))
int pthread_cond_timedwait(pthread_cond_t *cv, pthread_mutex_t *m,
                           const struct timespec *abstime)
{
  if (!cv || !m) return EINVAL;
  const uint32_t state = __atomic_load_n(&cond_of(cv)->state, __ATOMIC_RELAXED);
  const int clock = (state & COND_CLOCK_MASK) ? CLOCK_MONOTONIC
                    : CLOCK_REALTIME;
  return cond_wait_common(cv, m, abstime, clock);
}

/* bionic's own extensions.  A guest built against the NDK calls these
 * directly, and UE's FPThreadEvent is one of the callers. */
__attribute__((visibility("default")))
int pthread_cond_clockwait(pthread_cond_t *cv, pthread_mutex_t *m,
                           clockid_t clock, const struct timespec *abstime)
{
  if (!cv || !m) return EINVAL;
  if (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) return EINVAL;
  return cond_wait_common(cv, m, abstime, clock);
}

__attribute__((visibility("default")))
int pthread_cond_timedwait_monotonic_np(pthread_cond_t *cv, pthread_mutex_t *m,
                                        const struct timespec *abstime)
{
  if (!cv || !m) return EINVAL;
  return cond_wait_common(cv, m, abstime, CLOCK_MONOTONIC);
}

__attribute__((visibility("default")))
int pthread_cond_timedwait_relative_np(pthread_cond_t *cv, pthread_mutex_t *m,
                                       const struct timespec *reltime)
{
  if (!cv || !m) return EINVAL;
  if (!reltime) return cond_wait_common(cv, m, 0, CLOCK_MONOTONIC);
  struct timespec now, abs;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    return EINVAL;
  abs.tv_sec = now.tv_sec + reltime->tv_sec;
  abs.tv_nsec = now.tv_nsec + reltime->tv_nsec;
  if (abs.tv_nsec >= 1000000000L) {
    abs.tv_nsec -= 1000000000L;
    ++abs.tv_sec;
  }
  return cond_wait_common(cv, m, &abs, CLOCK_MONOTONIC);
}


/* ---- _FORTIFY_SOURCE ----------------------------------------------------
 *
 * Android builds application code with _FORTIFY_SOURCE, so the calls in the
 * binary are not `strlen`/`memcpy` but `__strlen_chk`/`__memcpy_chk`: the
 * plain arguments plus the destination size the compiler knows, and an abort
 * when the operation would not fit.  They are ordinary in-process code on a
 * device -- the check is one comparison in front of the same routine.
 *
 * As emulator traps they were the single most expensive thing this process
 * did.  On Cross Worlds' post-title load `__strlen_chk` alone was 96% of
 * every SVC, 1.4 million JIT exits every ten seconds -- one every 3,224 guest
 * instructions -- and the SVC round trip came to a third of all run time.
 * The check is a comparison; the exit was the work.
 *
 * So the check lives here, in front of the plain function the emulator
 * already provides as guest code, and only a *failing* check leaves the
 * guest -- through lunaria_fortify_fatal(), which prints and aborts exactly
 * as bionic's __fortify_fatal() does.  The sizes compared are the same ones
 * the emulator's own FORTIFY block compared before.
 *
 * strlen is spelled out rather than imported: it is the hot one, and a local
 * definition cannot be resolved to anything but this code.  The others call
 * the plain entry point by name, as bionic's do. */

/* memcpy is implemented below; memmove/memset bind to the emulator's
 * guest-side stubs.  This file is built with _FORTIFY_SOURCE off, so a call
 * to one of them here is a call to the plain function and not a recursion
 * back into the wrapper below it. */

/* Reports the violation and ends the process.  Never returns. */
extern void lunaria_fortify_fatal(const char *what, size_t want, size_t have);

/* Word-at-a-time, aligning down first: an 8-aligned load cannot cross into a
 * page the string does not already reach, so the bytes before the start can
 * simply be masked off. */
static size_t lun_strlen(const char *s)
{
  const char *p = s;
  while (((uintptr_t)p & 7u) != 0u) {
    if (*p == '\0') return (size_t)(p - s);
    ++p;
  }
  for (;;) {
    uint64_t v;
    __builtin_memcpy(&v, p, 8);
    const uint64_t z = (v - 0x0101010101010101ull) & ~v &
                       0x8080808080808080ull;
    if (z) return (size_t)(p - s) + (size_t)(__builtin_ctzll(z) >> 3);
    p += 8;
  }
}

__attribute__((visibility("default")))
size_t __strlen_chk(const char *s, size_t s_len)
{
  const size_t n = lun_strlen(s);
  /* The string has to *end* inside the object, so the terminator counts. */
  if (__builtin_expect(n + 1u > s_len, 0))
    lunaria_fortify_fatal("strlen", n + 1u, s_len);
  return n;
}

__attribute__((visibility("default")))
void *__memcpy_chk(void *dst, const void *src, size_t n, size_t dst_len)
{
  if (__builtin_expect(n > dst_len, 0))
    lunaria_fortify_fatal("memcpy", n, dst_len);
  return memcpy(dst, src, n);
}

__attribute__((visibility("default")))
void *__memmove_chk(void *dst, const void *src, size_t n, size_t dst_len)
{
  if (__builtin_expect(n > dst_len, 0))
    lunaria_fortify_fatal("memmove", n, dst_len);
  return memmove(dst, src, n);
}

__attribute__((visibility("default")))
void *__memset_chk(void *dst, int c, size_t n, size_t dst_len)
{
  if (__builtin_expect(n > dst_len, 0))
    lunaria_fortify_fatal("memset", n, dst_len);
  return memset(dst, c, n);
}

__attribute__((visibility("default")))
char *__strcpy_chk(char *dst, const char *src, size_t dst_len)
{
  const size_t n = lun_strlen(src) + 1u;
  if (__builtin_expect(n > dst_len, 0))
    lunaria_fortify_fatal("strcpy", n, dst_len);
  memcpy(dst, src, n);
  return dst;
}

__attribute__((visibility("default")))
char *__stpcpy_chk(char *dst, const char *src, size_t dst_len)
{
  const size_t n = lun_strlen(src) + 1u;
  if (__builtin_expect(n > dst_len, 0))
    lunaria_fortify_fatal("stpcpy", n, dst_len);
  memcpy(dst, src, n);
  return dst + n - 1u;
}

__attribute__((visibility("default")))
char *__strcat_chk(char *dst, const char *src, size_t dst_len)
{
  const size_t have = lun_strlen(dst);
  const size_t n = have + lun_strlen(src) + 1u;
  if (__builtin_expect(n > dst_len, 0))
    lunaria_fortify_fatal("strcat", n, dst_len);
  memcpy(dst + have, src, n - have);
  return dst;
}

/* strncpy pads the destination to `n` bytes, so the operation is `n` bytes
 * wide whatever the source's length is. */
__attribute__((visibility("default")))
char *__strncpy_chk(char *dst, const char *src, size_t n, size_t dst_len)
{
  if (__builtin_expect(n > dst_len, 0))
    lunaria_fortify_fatal("strncpy", n, dst_len);
  size_t i = 0;
  for (; i < n && src[i] != '\0'; ++i) dst[i] = src[i];
  for (; i < n; ++i) dst[i] = '\0';
  return dst;
}

__attribute__((visibility("default")))
char *__strncat_chk(char *dst, const char *src, size_t n, size_t dst_len)
{
  const size_t have = lun_strlen(dst);
  size_t add = 0;
  while (add < n && src[add] != '\0') ++add;
  if (__builtin_expect(have + add + 1u > dst_len, 0))
    lunaria_fortify_fatal("strncat", have + add + 1u, dst_len);
  memcpy(dst + have, src, add);
  dst[have + add] = '\0';
  return dst;
}

/* ---- gettimeofday -------------------------------------------------------
 *
 * The vDSO does this on a device: the architected counter and a published
 * offset, no kernel entry.  Unity polls it at the start and end of nearly every
 * engine job, which came to ten thousand JIT exits a second in the Genshin
 * world.  The emulator publishes whether CNTVCT_EL0 is the wall clock in
 * CNTFRQ ticks (it is not under LUNARIA_A64_CNTVCT=ticks) and the offset that
 * turns the monotonic clock the counter is derived from into CLOCK_REALTIME.
 * Anything it cannot answer from those goes to the kernel call, so the result
 * and the errno are the handler's. */
__attribute__((visibility("default"))) uint64_t lunaria_wall_counter = 0;
__attribute__((visibility("default"))) int64_t lunaria_realtime_offset_ns = 0;

#include <sys/time.h>

static long lun_syscall2(long nr, long a, long b)
{
  register long x0 __asm__("x0") = a;
  register long x1 __asm__("x1") = b;
  register long x8 __asm__("x8") = nr;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory", "cc");
  return x0;
}

/* sched_yield(): give the CPU to another runnable thread, or return at once
 * when there is none -- which is all the kernel does.  The emulator publishes
 * how many guest threads are runnable and waiting for an engine at 0x0E314000
 * (SCHED_READY in arm_exec.cpp, beside the futex table), so a spin loop
 * `while (!done) sched_yield();` with nobody waiting stays in the guest, and
 * one with somebody waiting hands its engine over on every turn instead of
 * every 32nd. */
#define LUNARIA_SCHED_READY ((const volatile uint32_t *)(LUNARIA_GUEST_BASE + 0x0E314000ull))
__attribute__((visibility("default")))
int sched_yield(void)
{
  if (*LUNARIA_SCHED_READY == 0u) return 0;
  return (int)lun_syscall2(124 /* __NR_sched_yield */, 0, 0);
}

__attribute__((visibility("default")))
int gettimeofday(struct timeval *tv, struct timezone *tz)
{
  if (__builtin_expect(!lunaria_wall_counter || tz || !tv, 0)) {
    const long r = lun_syscall2(169 /* __NR_gettimeofday */, (long)tv, (long)tz);
    if (r < 0) {
      *__errno() = (int)-r;
      return -1;
    }
    return 0;
  }
  uint64_t c;
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(c));
  /* 1e9 / 19.2e6 == 625 / 12; split so ns * freq cannot overflow. */
  const uint64_t freq = 19200000u;
  const int64_t ns = (int64_t)((c / freq) * 1000000000ull + (c % freq) * 625u / 12u) +
                     lunaria_realtime_offset_ns;
  int64_t *out = (int64_t *)tv;   /* struct timeval { time_t; suseconds_t; } on LP64 */
  out[0] = ns / 1000000000;
  out[1] = (ns % 1000000000) / 1000;
  return 0;
}

/* ---- libc calls that never needed the emulator ------------------------
 *
 * Each of these used to trap out of the JIT -- the arguments copied, the ARM
 * lock taken, a host function run, the result copied back -- to do a few dozen
 * instructions of arithmetic on memory the guest already owns.  The game calls
 * atof, strchr, localtime_r and fopen-driven parsing millions of times in a
 * session, and the trap, not the work, was the cost.  Here they are plain C. */

/* random()/rand()/srandom()/srand(): bionic's additive feedback generator
 * (TYPE_3, degree 31), the same words and steps as luna_prng31 in arm_exec.h
 * so the sequences are unchanged.  One generator per process, as in bionic. */
static struct {
  uint32_t words[31];
  unsigned char front, rear, seeded;
  uint32_t lock;
} lun_rng;

static inline void lun_rng_lock(void)
{
  while (__atomic_exchange_n(&lun_rng.lock, 1u, __ATOMIC_ACQUIRE)) {
    while (__atomic_load_n(&lun_rng.lock, __ATOMIC_RELAXED)) {
#if defined(__aarch64__)
      __asm__ volatile("yield" ::: "memory");
#endif
    }
  }
}

static inline void lun_rng_unlock(void)
{
  __atomic_store_n(&lun_rng.lock, 0u, __ATOMIC_RELEASE);
}

static uint32_t lun_rng_step(void)
{
  const uint32_t sum = lun_rng.words[lun_rng.front] + lun_rng.words[lun_rng.rear];
  lun_rng.words[lun_rng.front] = sum;
  if (++lun_rng.front == 31) lun_rng.front = 0;
  if (++lun_rng.rear == 31) lun_rng.rear = 0;
  return sum >> 1;
}

static void lun_rng_seed(uint32_t seed)
{
  int64_t word = seed;
  if (word > 2147483647) word -= 4294967296ll;
  lun_rng.words[0] = seed;
  for (unsigned i = 1; i < 31; ++i) {
    word = (word * 16807) % 2147483647ll;
    if (word <= 0) word += 2147483647ll;
    lun_rng.words[i] = (uint32_t)word;
  }
  lun_rng.front = 3;
  lun_rng.rear = 0;
  lun_rng.seeded = 1;
  for (unsigned i = 0; i < 310; ++i) (void)lun_rng_step();
}

__attribute__((visibility("default")))
long random(void)
{
  lun_rng_lock();
  if (!lun_rng.seeded) lun_rng_seed(1);
  const uint32_t v = lun_rng_step();
  lun_rng_unlock();
  return (long)v;
}

__attribute__((visibility("default")))
int rand(void)
{
  return (int)random();
}

__attribute__((visibility("default")))
void srandom(unsigned int seed)
{
  lun_rng_lock();
  lun_rng_seed(seed);
  lun_rng_unlock();
}

__attribute__((visibility("default")))
void srand(unsigned int seed)
{
  srandom(seed);
}

/* strchr(): the terminator is part of the string, so strchr(s, 0) finds it. */
__attribute__((visibility("default")))
char *strchr(const char *s, int c)
{
  const char ch = (char)c;
  for (; (uintptr_t)s & 7u; ++s) {
    if (*s == ch) return (char *)s;
    if (!*s) return 0;
  }
  /* An aligned word never reaches into a page the string does not. */
  const uint64_t ones = 0x0101010101010101ull, tops = 0x8080808080808080ull;
  const uint64_t all = ones * (unsigned char)c;
  for (;; s += 8) {
    uint64_t w;
    __builtin_memcpy(&w, s, 8);
    const uint64_t x = w ^ all;
    /* The lowest bit set is that of the first byte that is 0 in w or in x. */
    const uint64_t hit = (((w - ones) & ~w) | ((x - ones) & ~x)) & tops;
    if (!hit) continue;
    s += __builtin_ctzll(hit) >> 3;
    return *s == ch ? (char *)s : 0;
  }
}

__attribute__((visibility("default")))
char *strdup(const char *s)
{
  size_t n = 0;
  while (s[n]) ++n;
  char *p = (char *)malloc(n + 1);
  if (p) __builtin_memcpy(p, s, n + 1);
  return p;
}

/* pthread_mutex_init()/destroy(): the mutex is two words (state, owner) whose
 * type lives in the state word, exactly where the inline lock and unlock
 * stubs read it.  The attribute holds the type in its low four bits and the
 * process-shared flag in bit 4; the mutex wants the type shifted to bit 14 and
 * the shared flag at 0x2000, which a NORMAL mutex does not carry. */
__attribute__((visibility("default")))
int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *attr)
{
  uint32_t type = 0, shared = 0;
  if (attr) {
    const uint32_t a = *(const uint32_t *)attr;
    type = a & 0xfu;
    if (type > 2u) type = 0;
    if (type && (a & 0x10u)) shared = 0x2000u;
  }
  uint32_t *w = (uint32_t *)m;
  w[1] = 0;
  w[0] = (type << 14) | shared;
  return 0;
}

__attribute__((visibility("default")))
int pthread_mutex_destroy(pthread_mutex_t *m)
{
  if (m) *(uint32_t *)m = 0;
  return 0;
}

extern int lunaria_mutex_trylock_fallback(pthread_mutex_t *m);

__attribute__((visibility("default")))
int pthread_mutex_trylock(pthread_mutex_t *m)
{
  enum {
    unlocked = 0, locked = 1, state_mask = 3,
    count_bit = 4, count_mask = 0x1ffc,
    shared_bit = 0x2000, recursive = 0x4000, errorcheck = 0x8000,
    type_mask = 0xc000,
  };
  if (!m) return lunaria_mutex_trylock_fallback(m);
  uint32_t *word = (uint32_t *)m;
  uint32_t state = __atomic_load_n(word, __ATOMIC_RELAXED);
  const uint32_t type = state & type_mask;
  if ((state >> 16) || (type != recursive && type != errorcheck))
    return lunaria_mutex_trylock_fallback(m);

  const uint32_t tid = (uint32_t)gettid();
  if ((state & state_mask) != unlocked &&
      __atomic_load_n(word + 1, __ATOMIC_RELAXED) == tid) {
    if (type == errorcheck) return EBUSY;
    if ((state & count_mask) == count_mask) return EAGAIN;
    /* Waiters can change the lock state, but only the owner increments depth. */
    __atomic_fetch_add(word, count_bit, __ATOMIC_RELAXED);
    return 0;
  }

  uint32_t free_state = state & (type_mask | shared_bit);
  if (!__atomic_compare_exchange_n(word, &free_state, free_state | locked,
                                   0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    return EBUSY;
  __atomic_store_n(word + 1, tid, __ATOMIC_RELAXED);
  return 0;
}

/* ---- <string.h> and friends --------------------------------------------
 * Byte loops, as in any libc; the hot ones (strlen, strcmp, memcpy, ...) have
 * their own stubs elsewhere.  None of these allocates or touches errno. */
#define LUN_EXPORT __attribute__((visibility("default")))

/* The fallback is the existing guest stub, including its native bulk path.
 * Clang guarantees that each fixed-size copy is inline, so even a build
 * that does not optimize these calls cannot recurse through memcpy. */
extern void *lunaria_memcpy_fallback(void *dst, const void *src, size_t count);

LUN_EXPORT void *memcpy(void *restrict dst, const void *restrict src, size_t count)
{
  unsigned char *d = dst;
  const unsigned char *s = src;
  if (count > 32) return lunaria_memcpy_fallback(dst, src, count);
  /* Fixed-width head and tail copies stay inside the range with unaligned
   * buffers. Choose the widest transfer that fits. */
  if (count >= 16) {
    size_t tail = count - 16;
    __builtin_memcpy_inline(d, s, 16);
    __builtin_memcpy_inline(d + tail, s + tail, 16);
  } else if (count >= 8) {
    size_t tail = count - 8;
    __builtin_memcpy_inline(d, s, 8);
    __builtin_memcpy_inline(d + tail, s + tail, 8);
  } else if (count >= 4) {
    size_t tail = count - 4;
    __builtin_memcpy_inline(d, s, 4);
    __builtin_memcpy_inline(d + tail, s + tail, 4);
  } else if (count >= 2) {
    size_t tail = count - 2;
    __builtin_memcpy_inline(d, s, 2);
    __builtin_memcpy_inline(d + tail, s + tail, 2);
  } else if (count != 0) {
    *d = *s;
  }
  return dst;
}

static inline int lun_lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

LUN_EXPORT char *strrchr(const char *s, int c)
{
  const char ch = (char)c;
  const char *last = 0;
  for (;; ++s) {
    if (*s == ch) last = s;
    if (!*s) return (char *)last;
  }
}

LUN_EXPORT char *strstr(const char *h, const char *n)
{
  if (!*n) return (char *)h;
  for (; *h; ++h) {
    if (*h != *n) continue;
    const char *a = h + 1, *b = n + 1;
    while (*b && *a == *b) { ++a; ++b; }
    if (!*b) return (char *)h;
  }
  return 0;
}

/* strcpy and strcat are written in terms of this, not of stpcpy(): inside a
 * function the compiler knows to be strcpy, a call to the library name stpcpy
 * whose result is unused is "a copy nobody reads" and is deleted, which turned
 * both into a bare `ret`.  A name it has no meaning for is just a loop. */
static __attribute__((noinline)) char *lun_copy(char *d, const char *s)
{
  while ((*d = *s) != 0) { ++d; ++s; }
  return d;
}

LUN_EXPORT char *stpcpy(char *d, const char *s)
{
  return lun_copy(d, s);
}

LUN_EXPORT char *strcpy(char *d, const char *s)
{
  lun_copy(d, s);
  return d;
}

LUN_EXPORT char *strncpy(char *d, const char *s, size_t n)
{
  size_t i = 0;
  for (; i < n && s[i]; ++i) d[i] = s[i];
  for (; i < n; ++i) d[i] = 0;
  return d;
}

LUN_EXPORT char *strcat(char *d, const char *s)
{
  char *e = d;
  while (*e) ++e;
  lun_copy(e, s);
  return d;
}

LUN_EXPORT char *strncat(char *d, const char *s, size_t n)
{
  char *e = d;
  while (*e) ++e;
  size_t i = 0;
  for (; i < n && s[i]; ++i) e[i] = s[i];
  e[i] = 0;
  return d;
}

LUN_EXPORT size_t strnlen(const char *s, size_t n)
{
  size_t i = 0;
  while (i < n && s[i]) ++i;
  return i;
}

LUN_EXPORT int strcasecmp(const char *a, const char *b)
{
  for (;; ++a, ++b) {
    const int x = lun_lower((unsigned char)*a), y = lun_lower((unsigned char)*b);
    if (x != y) return x - y;
    if (!x) return 0;
  }
}

LUN_EXPORT int strncasecmp(const char *a, const char *b, size_t n)
{
  for (; n; --n, ++a, ++b) {
    const int x = lun_lower((unsigned char)*a), y = lun_lower((unsigned char)*b);
    if (x != y) return x - y;
    if (!x) return 0;
  }
  return 0;
}

static inline bool lun_in_set(char c, const char *set)
{
  for (; *set; ++set) if (*set == c) return true;
  return false;
}

LUN_EXPORT size_t strspn(const char *s, const char *accept)
{
  size_t i = 0;
  while (s[i] && lun_in_set(s[i], accept)) ++i;
  return i;
}

LUN_EXPORT size_t strcspn(const char *s, const char *reject)
{
  size_t i = 0;
  while (s[i] && !lun_in_set(s[i], reject)) ++i;
  return i;
}

LUN_EXPORT char *strpbrk(const char *s, const char *accept)
{
  for (; *s; ++s) if (lun_in_set(*s, accept)) return (char *)s;
  return 0;
}

LUN_EXPORT char *strndup(const char *s, size_t n)
{
  const size_t len = strnlen(s, n);
  char *p = (char *)malloc(len + 1);
  if (!p) return 0;
  __builtin_memcpy(p, s, len);
  p[len] = 0;
  return p;
}

LUN_EXPORT size_t strlcpy(char *d, const char *s, size_t n)
{
  size_t len = 0;
  while (s[len]) ++len;
  if (n) {
    const size_t c = len < n - 1 ? len : n - 1;
    for (size_t i = 0; i < c; ++i) d[i] = s[i];
    d[c] = 0;
  }
  return len;
}

LUN_EXPORT size_t strlcat(char *d, const char *s, size_t n)
{
  size_t dl = strnlen(d, n), sl = 0;
  while (s[sl]) ++sl;
  if (dl == n) return n + sl;
  const size_t c = sl < n - dl - 1 ? sl : n - dl - 1;
  for (size_t i = 0; i < c; ++i) d[dl + i] = s[i];
  d[dl + c] = 0;
  return dl + sl;
}

LUN_EXPORT int memcmp(const void *a, const void *b, size_t n)
{
  const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
  size_t i = 0;
  for (; n - i >= 8; i += 8) {
    uint64_t v, w;
    __builtin_memcpy(&v, x + i, 8);
    __builtin_memcpy(&w, y + i, 8);
    if (v == w) continue;
    i += (size_t)__builtin_ctzll(v ^ w) >> 3;
    return (int)x[i] - (int)y[i];
  }
  for (; i < n; ++i)
    if (x[i] != y[i]) return (int)x[i] - (int)y[i];
  return 0;
}

LUN_EXPORT int bcmp(const void *a, const void *b, size_t n)
{
  return memcmp(a, b, n);
}

LUN_EXPORT void *memrchr(const void *s, int c, size_t n)
{
  const unsigned char *p = (const unsigned char *)s;
  while (n--) if (p[n] == (unsigned char)c) return (void *)(p + n);
  return 0;
}

LUN_EXPORT void *memmem(const void *h, size_t hl, const void *n, size_t nl)
{
  const unsigned char *hp = (const unsigned char *)h, *np = (const unsigned char *)n;
  if (!nl) return (void *)h;
  if (nl > hl) return 0;
  for (size_t i = 0; i + nl <= hl; ++i)
    if (hp[i] == np[0] && !memcmp(hp + i, np, nl)) return (void *)(hp + i);
  return 0;
}

LUN_EXPORT char *strtok_r(char *s, const char *delim, char **save)
{
  if (!s) s = *save;
  if (!s) return 0;
  s += strspn(s, delim);
  if (!*s) { *save = 0; return 0; }
  char *tok = s;
  s += strcspn(s, delim);
  if (*s) { *s = 0; *save = s + 1; } else *save = 0;
  return tok;
}

LUN_EXPORT char *strtok(char *s, const char *delim)
{
  static char *save;
  return strtok_r(s, delim, &save);
}

LUN_EXPORT char *strsep(char **sp, const char *delim)
{
  char *s = *sp;
  if (!s) return 0;
  char *e = s + strcspn(s, delim);
  if (*e) { *e = 0; *sp = e + 1; } else *sp = 0;
  return s;
}

LUN_EXPORT int abs(int v) { return v < 0 ? -v : v; }
LUN_EXPORT long labs(long v) { return v < 0 ? -v : v; }
LUN_EXPORT long long llabs(long long v) { return v < 0 ? -v : v; }

/* <ctype.h> in the C locale: bytes 0..127 are classified, everything above is
 * not a letter, digit or anything else, and -1 (EOF) is in no class. */
#define LUN_CTYPE(name, expr) \
  LUN_EXPORT int name(int c) { return (unsigned)c < 128u ? (expr) : 0; }
LUN_CTYPE(isalpha,  (c | 32) >= 'a' && (c | 32) <= 'z')
LUN_CTYPE(isupper,  c >= 'A' && c <= 'Z')
LUN_CTYPE(islower,  c >= 'a' && c <= 'z')
LUN_CTYPE(isalnum,  ((c | 32) >= 'a' && (c | 32) <= 'z') || (c >= '0' && c <= '9'))
LUN_CTYPE(isxdigit, (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'f'))
LUN_CTYPE(isprint,  c >= 32 && c < 127)
LUN_CTYPE(isgraph,  c > 32 && c < 127)
LUN_CTYPE(ispunct,  c > 32 && c < 127 && !(((c | 32) >= 'a' && (c | 32) <= 'z') || (c >= '0' && c <= '9')))
LUN_CTYPE(iscntrl,  c < 32 || c == 127)
LUN_CTYPE(isblank,  c == ' ' || c == '\t')
LUN_EXPORT int isascii(int c) { return (unsigned)c < 128u; }
LUN_EXPORT int toascii(int c) { return c & 0x7f; }
LUN_EXPORT int toupper(int c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }

typedef struct { int quot, rem; } lun_div_t;
typedef struct { long quot, rem; } lun_ldiv_t;
typedef struct { long long quot, rem; } lun_lldiv_t;
LUN_EXPORT lun_div_t div(int n, int d) { lun_div_t r = { n / d, n % d }; return r; }
LUN_EXPORT lun_ldiv_t ldiv(long n, long d) { lun_ldiv_t r = { n / d, n % d }; return r; }
LUN_EXPORT lun_lldiv_t lldiv(long long n, long long d) { lun_lldiv_t r = { n / d, n % d }; return r; }
LUN_EXPORT int ffs(int v) { return v ? __builtin_ctz((unsigned)v) + 1 : 0; }

LUN_EXPORT char *strcasestr(const char *h, const char *n)
{
  if (!*n) return (char *)h;
  for (; *h; ++h) {
    const char *a = h, *b = n;
    while (*a && *b && lun_lower((unsigned char)*a) == lun_lower((unsigned char)*b)) { ++a; ++b; }
    if (!*b) return (char *)h;
  }
  return 0;
}

LUN_EXPORT void *memccpy(void *d, const void *s, int c, size_t n)
{
  unsigned char *dp = (unsigned char *)d;
  const unsigned char *sp = (const unsigned char *)s;
  for (size_t i = 0; i < n; ++i) {
    dp[i] = sp[i];
    if (sp[i] == (unsigned char)c) return dp + i + 1;
  }
  return 0;
}

/* <wchar.h>: wchar_t is 32 bits on Android.  The loops are named differently
 * from the functions they implement so the compiler cannot turn one back into a
 * call to itself. */
typedef int lun_wchar;

static __attribute__((noinline)) size_t lun_wlen(const lun_wchar *s)
{
  size_t n = 0;
  while (s[n]) ++n;
  return n;
}

LUN_EXPORT size_t wcslen(const lun_wchar *s) { return lun_wlen(s); }

LUN_EXPORT size_t wcsnlen(const lun_wchar *s, size_t n)
{
  size_t i = 0;
  while (i < n && s[i]) ++i;
  return i;
}

LUN_EXPORT int wcscmp(const lun_wchar *a, const lun_wchar *b)
{
  for (;; ++a, ++b) {
    if (*a != *b) return *a < *b ? -1 : 1;
    if (!*a) return 0;
  }
}

LUN_EXPORT int wcsncmp(const lun_wchar *a, const lun_wchar *b, size_t n)
{
  for (; n; --n, ++a, ++b) {
    if (*a != *b) return *a < *b ? -1 : 1;
    if (!*a) return 0;
  }
  return 0;
}

LUN_EXPORT lun_wchar *wcscpy(lun_wchar *d, const lun_wchar *s)
{
  lun_wchar *r = d;
  while ((*d = *s) != 0) { ++d; ++s; }
  return r;
}

LUN_EXPORT lun_wchar *wcsncpy(lun_wchar *d, const lun_wchar *s, size_t n)
{
  size_t i = 0;
  for (; i < n && s[i]; ++i) d[i] = s[i];
  for (; i < n; ++i) d[i] = 0;
  return d;
}

LUN_EXPORT lun_wchar *wcscat(lun_wchar *d, const lun_wchar *s)
{
  lun_wchar *e = d + lun_wlen(d);
  while ((*e = *s) != 0) { ++e; ++s; }
  return d;
}

LUN_EXPORT lun_wchar *wcsncat(lun_wchar *d, const lun_wchar *s, size_t n)
{
  lun_wchar *e = d + lun_wlen(d);
  size_t i = 0;
  for (; i < n && s[i]; ++i) e[i] = s[i];
  e[i] = 0;
  return d;
}

LUN_EXPORT lun_wchar *wmemcpy(lun_wchar *d, const lun_wchar *s, size_t n)
{
  __builtin_memcpy(d, s, n * sizeof(lun_wchar));
  return d;
}

LUN_EXPORT lun_wchar *wmemmove(lun_wchar *d, const lun_wchar *s, size_t n)
{
  __builtin_memmove(d, s, n * sizeof(lun_wchar));
  return d;
}

LUN_EXPORT lun_wchar *wmemset(lun_wchar *d, lun_wchar c, size_t n)
{
  for (size_t i = 0; i < n; ++i) d[i] = c;
  return d;
}

LUN_EXPORT int wmemcmp(const lun_wchar *a, const lun_wchar *b, size_t n)
{
  for (size_t i = 0; i < n; ++i)
    if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
  return 0;
}

LUN_EXPORT lun_wchar *wmemchr(const lun_wchar *s, lun_wchar c, size_t n)
{
  for (size_t i = 0; i < n; ++i) if (s[i] == c) return (lun_wchar *)(s + i);
  return 0;
}

/* qsort()/bsearch(): the comparator is guest code, so sorting here keeps every
 * comparison in the JIT; the emulator's version left it for each one.  qsort is
 * the BSD one bionic uses: median of three (nine for long arrays), three-way
 * partition, insertion sort for short or already-ordered runs, recursion on the
 * smaller side. */
typedef int (*lun_cmp_fn)(const void *, const void *);

static void lun_swap(char *a, char *b, size_t n)
{
  if (((uintptr_t)a | (uintptr_t)b | n) % 8 == 0) {
    uint64_t *x = (uint64_t *)a, *y = (uint64_t *)b;
    for (n /= 8; n; --n) { const uint64_t t = *x; *x++ = *y; *y++ = t; }
  } else {
    while (n--) { const char t = *a; *a++ = *b; *b++ = t; }
  }
}

static char *lun_med3(char *a, char *b, char *c, lun_cmp_fn cmp)
{
  return cmp(a, b) < 0
           ? (cmp(b, c) < 0 ? b : (cmp(a, c) < 0 ? c : a))
           : (cmp(b, c) > 0 ? b : (cmp(a, c) < 0 ? a : c));
}

static void lun_insertion(char *a, size_t n, size_t es, lun_cmp_fn cmp)
{
  for (char *pm = a + es; pm < a + n * es; pm += es)
    for (char *pl = pm; pl > a && cmp(pl - es, pl) > 0; pl -= es)
      lun_swap(pl, pl - es, es);
}

LUN_EXPORT void qsort(void *base, size_t n, size_t es, lun_cmp_fn cmp)
{
  char *a = (char *)base;
  if (!es) return;
  for (;;) {
    if (n < 7) { lun_insertion(a, n, es, cmp); return; }
    char *pm = a + (n / 2) * es;
    if (n > 7) {
      char *pl = a, *pn = a + (n - 1) * es;
      if (n > 40) {
        const size_t d = (n / 8) * es;
        pl = lun_med3(pl, pl + d, pl + 2 * d, cmp);
        pm = lun_med3(pm - d, pm, pm + d, cmp);
        pn = lun_med3(pn - 2 * d, pn - d, pn, cmp);
      }
      pm = lun_med3(pl, pm, pn, cmp);
    }
    lun_swap(a, pm, es);
    char *pa = a + es, *pb = pa, *pc = a + (n - 1) * es, *pd = pc;
    int swapped = 0;
    for (;;) {
      int r;
      while (pb <= pc && (r = cmp(pb, a)) <= 0) {
        if (r == 0) { swapped = 1; lun_swap(pa, pb, es); pa += es; }
        pb += es;
      }
      while (pb <= pc && (r = cmp(pc, a)) >= 0) {
        if (r == 0) { swapped = 1; lun_swap(pc, pd, es); pd -= es; }
        pc -= es;
      }
      if (pb > pc) break;
      lun_swap(pb, pc, es);
      swapped = 1;
      pb += es;
      pc -= es;
    }
    if (!swapped) { lun_insertion(a, n, es, cmp); return; }
    char *pn = a + n * es;
    size_t r = (size_t)(pa - a) < (size_t)(pb - pa) ? (size_t)(pa - a) : (size_t)(pb - pa);
    if (r) lun_swap(a, pb - r, r);
    r = (size_t)(pd - pc) < (size_t)(pn - pd) - es ? (size_t)(pd - pc) : (size_t)(pn - pd) - es;
    if (r) lun_swap(pb, pn - r, r);
    if ((r = (size_t)(pb - pa)) > es) qsort(a, r / es, es, cmp);
    if ((r = (size_t)(pd - pc)) > es) { a = pn - r; n = r / es; continue; }
    return;
  }
}

LUN_EXPORT void *bsearch(const void *key, const void *base, size_t n, size_t es, lun_cmp_fn cmp)
{
  const char *b = (const char *)base;
  for (size_t lim = n; lim; lim >>= 1) {
    const char *p = b + (lim >> 1) * es;
    const int c = cmp(key, p);
    if (!c) return (void *)p;
    if (c > 0) { b = p + es; --lim; }
  }
  return 0;
}

/* The printf family's two checked entry points, which is how the NDK headers
 * reach vsnprintf/snprintf/sprintf.  Integers, characters and strings are
 * formatted here; a conversion that needs the floating-point or wide-character
 * machinery (f e g a n, %ls, %lc, an unknown letter) hands the whole call to
 * the emulator's vsnprintf instead, from the untouched argument list. */
#include <stdarg.h>

extern int lunaria_host_vsnprintf(char *, size_t, const char *, va_list);
extern void lunaria_fortify_fatal(const char *what, size_t want, size_t have);

struct lun_out { char *buf; size_t cap, len; };

static inline void lun_put(struct lun_out *o, char c)
{
  if (o->len + 1 < o->cap) o->buf[o->len] = c;
  ++o->len;
}

static void lun_pad(struct lun_out *o, char c, long n)
{
  while (n-- > 0) lun_put(o, c);
}

/* -1: not handled here. */
static int lun_vformat(struct lun_out *o, const char *f, va_list ap)
{
  while (*f) {
    if (*f != '%') { lun_put(o, *f++); continue; }
    ++f;
    bool left = false, plus = false, space = false, alt = false, zero = false;
    for (;; ++f) {
      if (*f == '-') left = true;
      else if (*f == '+') plus = true;
      else if (*f == ' ') space = true;
      else if (*f == '#') alt = true;
      else if (*f == '0') zero = true;
      else break;
    }
    long width = 0, prec = -1;
    if (*f == '*') {
      width = va_arg(ap, int);
      if (width < 0) { left = true; width = -width; }
      ++f;
    } else {
      while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
    }
    if (*f == '.') {
      ++f;
      prec = 0;
      if (*f == '*') { prec = va_arg(ap, int); if (prec < 0) prec = -1; ++f; }
      else while (*f >= '0' && *f <= '9') prec = prec * 10 + (*f++ - '0');
    }
    int lng = 0;                              /* 0 int, 1 long, 2 long long, -1 short, -2 char */
    for (;; ++f) {
      if (*f == 'l') lng = lng >= 1 ? 2 : 1;
      else if (*f == 'h') lng = lng <= -1 ? -2 : -1;
      else if (*f == 'z' || *f == 't' || *f == 'j') lng = 1;
      else break;
    }
    const char conv = *f++;
    if (conv == '%') { lun_put(o, '%'); continue; }
    if (conv == 'c') {
      if (lng) return -1;
      const char c = (char)va_arg(ap, int);
      if (!left) lun_pad(o, ' ', width - 1);
      lun_put(o, c);
      if (left) lun_pad(o, ' ', width - 1);
      continue;
    }
    if (conv == 's') {
      if (lng) return -1;
      const char *str = va_arg(ap, const char *);
      if (!str) str = "(null)";
      size_t n = 0;
      while ((prec < 0 || (long)n < prec) && str[n]) ++n;
      if (!left) lun_pad(o, ' ', width - (long)n);
      for (size_t i = 0; i < n; ++i) lun_put(o, str[i]);
      if (left) lun_pad(o, ' ', width - (long)n);
      continue;
    }
    const bool is_signed = conv == 'd' || conv == 'i';
    const bool is_ptr = conv == 'p';
    if (!is_signed && conv != 'u' && conv != 'x' && conv != 'X' && conv != 'o' && !is_ptr) return -1;
    uint64_t v;
    bool neg = false;
    if (is_ptr) {
      v = (uint64_t)(uintptr_t)va_arg(ap, void *);
      alt = true;
    } else if (is_signed) {
      int64_t sv = lng >= 2 || lng == 1 ? va_arg(ap, long) : (int64_t)va_arg(ap, int);
      if (lng == -1) sv = (short)sv;
      else if (lng == -2) sv = (signed char)sv;
      neg = sv < 0;
      v = neg ? (uint64_t)0 - (uint64_t)sv : (uint64_t)sv;
    } else {
      v = lng >= 1 ? va_arg(ap, unsigned long) : (uint64_t)va_arg(ap, unsigned int);
      if (lng == -1) v = (unsigned short)v;
      else if (lng == -2) v = (unsigned char)v;
    }
    const unsigned base = (conv == 'x' || conv == 'X' || is_ptr) ? 16u : conv == 'o' ? 8u : 10u;
    const char *digits = conv == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[24];
    size_t nd = 0;
    if (v || prec != 0 || is_ptr) {
      do { tmp[nd++] = digits[v % base]; v /= base; } while (v);
    }
    const bool zero_value = nd == 1 && tmp[0] == '0';
    const char *prefix = "";
    size_t plen = 0;
    if (is_signed) {
      prefix = neg ? "-" : plus ? "+" : space ? " " : "";
      plen = *prefix ? 1 : 0;
    } else if (alt && base == 16 && !zero_value) {
      prefix = conv == 'X' ? "0X" : "0x";
      plen = 2;
    } else if (is_ptr && zero_value) {
      prefix = "0x";
      plen = 2;
    }
    long zeros = prec > (long)nd ? prec - (long)nd : 0;
    if (alt && base == 8 && zeros == 0 && !(nd == 1 && tmp[0] == '0') && nd) zeros = 1;
    const long body = (long)plen + zeros + (long)nd;
    if (zero && !left && prec < 0 && width > body) zeros += width - body;
    const long total = (long)plen + zeros + (long)nd;
    if (!left) lun_pad(o, ' ', width - total);
    for (size_t i = 0; i < plen; ++i) lun_put(o, prefix[i]);
    lun_pad(o, '0', zeros);
    while (nd) lun_put(o, tmp[--nd]);
    if (left) lun_pad(o, ' ', width - total);
  }
  return 0;
}

static int lun_vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap)
{
  va_list copy;
  va_copy(copy, ap);
  struct lun_out o = { buf, cap, 0 };
  const int rc = lun_vformat(&o, fmt, copy);
  va_end(copy);
  if (rc < 0) return lunaria_host_vsnprintf(buf, cap, fmt, ap);
  if (cap) buf[o.len < cap ? o.len : cap - 1] = 0;
  return (int)o.len;
}

LUN_EXPORT int __vsnprintf_chk(char *buf, size_t maxlen, int flags, size_t slen, const char *fmt, va_list ap)
{
  (void)flags;
  if (slen < maxlen) lunaria_fortify_fatal("vsnprintf: prevented write past end of buffer", maxlen, slen);
  return lun_vsnprintf(buf, maxlen, fmt, ap);
}

LUN_EXPORT int __snprintf_chk(char *buf, size_t maxlen, int flags, size_t slen, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  const int r = __vsnprintf_chk(buf, maxlen, flags, slen, fmt, ap);
  va_end(ap);
  return r;
}

LUN_EXPORT int vsnprintf(char *buf, size_t n, const char *fmt, va_list ap)
{
  return lun_vsnprintf(buf, n, fmt, ap);
}

LUN_EXPORT int snprintf(char *buf, size_t n, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  const int r = lun_vsnprintf(buf, n, fmt, ap);
  va_end(ap);
  return r;
}

/* sprintf has no bound; the formatter is given the largest one an int result
 * can describe. */
LUN_EXPORT int vsprintf(char *buf, const char *fmt, va_list ap)
{
  return lun_vsnprintf(buf, 0x7fffffffu, fmt, ap);
}

LUN_EXPORT int sprintf(char *buf, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  const int r = lun_vsnprintf(buf, 0x7fffffffu, fmt, ap);
  va_end(ap);
  return r;
}

LUN_EXPORT int __vsprintf_chk(char *buf, int flags, size_t slen, const char *fmt, va_list ap)
{
  (void)flags;
  const int r = lun_vsnprintf(buf, slen, fmt, ap);
  if (r >= 0 && (size_t)r >= slen) lunaria_fortify_fatal("vsprintf: prevented write past end of buffer", (size_t)r + 1, slen);
  return r;
}

LUN_EXPORT int __sprintf_chk(char *buf, int flags, size_t slen, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  const int r = __vsprintf_chk(buf, flags, slen, fmt, ap);
  va_end(ap);
  return r;
}

/* atof(): the decimal strings a game parses are short and exact -- at most 15
 * significant digits and a small exponent -- and for those one multiply or
 * divide by a power of ten is correctly rounded (the mantissa and the power
 * are both exact doubles).  Anything else (more digits, a large exponent,
 * hexadecimal, inf/nan, a locale-free surprise) goes to the emulator's strtod,
 * which is the complete implementation. */
extern double strtod(const char *, char **);

__attribute__((visibility("default")))
double atof(const char *s)
{
  static const double p10[23] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
  };
  const char *p = s;
  while (*p == ' ' || (*p >= '\t' && *p <= '\r')) ++p;
  bool neg = false;
  if (*p == '-' || *p == '+') neg = *p++ == '-';
  uint64_t mant = 0;
  int digits = 0, exp10 = 0;
  bool any = false;
  for (; *p >= '0' && *p <= '9'; ++p) {
    any = true;
    if (digits || *p != '0') {
      if (++digits > 15) return strtod(s, 0);
      mant = mant * 10 + (uint64_t)(*p - '0');
    }
  }
  if (*p == '.') {
    for (++p; *p >= '0' && *p <= '9'; ++p) {
      any = true;
      if (digits || *p != '0') {
        if (++digits > 15) return strtod(s, 0);
        mant = mant * 10 + (uint64_t)(*p - '0');
      }
      --exp10;
    }
  }
  if (!any) return strtod(s, 0);          /* inf, nan, hex, no number at all */
  if (*p == 'e' || *p == 'E') {
    const char *q = p + 1;
    bool eneg = false;
    if (*q == '-' || *q == '+') eneg = *q++ == '-';
    if (*q >= '0' && *q <= '9') {
      int e = 0;
      for (; *q >= '0' && *q <= '9'; ++q)
        if (e < 10000) e = e * 10 + (*q - '0');
      exp10 += eneg ? -e : e;
    }
  }
  if (*s == '0' && (s[1] | 0x20) == 'x') return strtod(s, 0);
  double v = (double)mant;                /* exact: at most 15 digits < 2^53 */
  if (mant && exp10) {
    if (exp10 > 22 || exp10 < -22) return strtod(s, 0);
    v = exp10 > 0 ? v * p10[exp10] : v / p10[-exp10];
  }
  return neg ? -v : v;
}

/* localtime_r()/gmtime_r(): calendar arithmetic, and for local time a table of
 * the zone's offset changes that the emulator publishes into lunaria_tz
 * whenever the zone is installed or tzset() runs (seq is odd while it writes).
 * Entry i holds from the instant `from` until the next entry's. */
struct lun_tz_entry {
  int64_t from;
  int32_t off;
  int32_t isdst;
  char abbr[8];
};
#define LUN_TZ_MAX 600
__attribute__((visibility("default"))) struct {
  uint32_t seq;
  uint32_t count;
  struct lun_tz_entry e[LUN_TZ_MAX];
} lunaria_tz;

static int lun_break(int64_t t, struct tm *r)
{
  int64_t days = t / 86400, rem = t % 86400;
  if (rem < 0) { rem += 86400; --days; }
  int64_t w = (days + 4) % 7;
  if (w < 0) w += 7;
  const int64_t z = days + 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const int64_t doe = z - era * 146097;
  const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  int64_t y = yoe + era * 400;
  const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const int64_t mp = (5 * doy + 2) / 153;
  const int64_t d = doy - (153 * mp + 2) / 5 + 1;
  const int64_t m = mp < 10 ? mp + 3 : mp - 9;
  if (m <= 2) ++y;
  if (y - 1900 > 2147483647ll || y - 1900 < -2147483647ll - 1) return -1;
  static const short before[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
  const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
  r->tm_sec = (int)(rem % 60);
  r->tm_min = (int)(rem / 60 % 60);
  r->tm_hour = (int)(rem / 3600);
  r->tm_mday = (int)d;
  r->tm_mon = (int)(m - 1);
  r->tm_year = (int)(y - 1900);
  r->tm_wday = (int)w;
  r->tm_yday = before[m - 1] + (int)d - 1 + (leap && m > 2 ? 1 : 0);
  r->tm_isdst = 0;
  return 0;
}

__attribute__((visibility("default")))
struct tm *gmtime_r(const time_t *timep, struct tm *r)
{
  if (lun_break((int64_t)*timep, r) < 0) {
    *__errno() = 75;                        /* EOVERFLOW */
    return 0;
  }
  r->tm_gmtoff = 0;
  r->tm_zone = "GMT";
  return r;
}

__attribute__((visibility("default")))
struct tm *localtime_r(const time_t *timep, struct tm *r)
{
  const int64_t t = (int64_t)*timep;
  int32_t off = 0, isdst = 0;
  const char *zone = "UTC";
  for (;;) {
    const uint32_t seq = __atomic_load_n(&lunaria_tz.seq, __ATOMIC_ACQUIRE);
    if (seq & 1u) continue;
    const uint32_t n = lunaria_tz.count;
    if (n) {
      uint32_t lo = 0, hi = n;              /* last entry with from <= t */
      while (hi - lo > 1) {
        const uint32_t mid = (lo + hi) / 2;
        if (lunaria_tz.e[mid].from <= t) lo = mid; else hi = mid;
      }
      off = lunaria_tz.e[lo].off;
      isdst = lunaria_tz.e[lo].isdst;
      zone = lunaria_tz.e[lo].abbr;
    }
    if (__atomic_load_n(&lunaria_tz.seq, __ATOMIC_ACQUIRE) == seq) break;
  }
  if (lun_break(t + off, r) < 0) {
    *__errno() = 75;
    return 0;
  }
  r->tm_isdst = isdst;
  r->tm_gmtoff = off;
  r->tm_zone = zone;
  return r;
}

/* ---- GL calls queued instead of trapped ----------------------------------
 *
 * Each entry point below appends its call to the calling
 * thread's ring, which lives in the thread block's OpenGL slot; the emulator
 * replays the ring, in order, before it does anything else for the thread.  A
 * call that cannot be queued (no ring, ring in use by another host thread that
 * shares this thread block, data too large) is made the ordinary way. */

enum {
#define LUN_X(n, a) LUN_GLI_##n,
  LUN_GLQ_PLAIN(LUN_X)
#undef LUN_X
#define LUN_X(n, p, c, b) LUN_GLI_##n,
  LUN_GLQ_ARRAY(LUN_X)
#undef LUN_X
  LUN_GLI_COUNT
};

/* Filled in by the emulator when it maps this library: the SVC number of each entry. */
__attribute__((visibility("default"))) uint32_t lunaria_glq_ids[LUN_GLI_COUNT];

extern long lunaria_gl_call(long svc, long a0, long a1, long a2, long a3, long a4, long a5);
extern void lunaria_gl_flush(void);

#define LUN_GLQ_WORDS (LUN_GLQ_RING_BYTES / 8u)

static __attribute__((noinline)) void lun_glq_now(unsigned idx, const uint64_t *a)
{
  lunaria_gl_call((long)lunaria_glq_ids[idx], (long)a[0], (long)a[1], (long)a[2],
                  (long)a[3], (long)a[4], (long)a[5]);
}

/* `data`/`dbytes`: an array the entry carries by value; argument `ptr` is then
 * rewritten to where the copy sits in the ring (a guest address like any other). */
static inline void lun_glq_push(unsigned idx, const uint64_t *a, const void *data,
                                uint32_t dbytes, int ptr)
{
  uint64_t *tp = (uint64_t *)__builtin_thread_pointer();
  uint64_t *q = (uint64_t *)tp[LUN_GLQ_SLOT];
  if (__builtin_expect(!q, 0)) {
    q = (uint64_t *)calloc(1, LUN_GLQ_RING_BYTES);
    if (!q) { lun_glq_now(idx, a); return; }
    tp[LUN_GLQ_SLOT] = (uint64_t)q;
  }
  const uint64_t need = 7u + (((uint64_t)dbytes + 7u) >> 3);
  for (int attempt = 0;; ++attempt) {
    if (__atomic_exchange_n(&q[1], 1u, __ATOMIC_ACQUIRE)) { lun_glq_now(idx, a); return; }
    if (q[0] + need <= LUN_GLQ_WORDS - 2u) break;
    __atomic_store_n(&q[1], 0u, __ATOMIC_RELEASE);
    if (attempt) { lun_glq_now(idx, a); return; }
    lunaria_gl_flush();                    /* the host replays and empties the ring */
  }
  uint64_t *e = q + 2u + q[0];
  e[0] = (uint64_t)lunaria_glq_ids[idx] | ((uint64_t)dbytes << 32);
  for (int i = 0; i < 6; ++i) e[1 + i] = a[i];
  if (dbytes) {
    __builtin_memcpy(e + 7, data, dbytes);
    e[1 + ptr] = (uint64_t)(uintptr_t)(e + 7);
  }
  q[0] += need;
  __atomic_store_n(&q[1], 0u, __ATOMIC_RELEASE);
}

#define LUN_X(n, na)                                                                \
  __attribute__((visibility("default")))                                            \
  void n(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) \
  {                                                                                 \
    const uint64_t a[6] = { a0, a1, a2, a3, a4, a5 };                               \
    lun_glq_push(LUN_GLI_##n, a, 0, 0, 0);                                          \
  }
LUN_GLQ_PLAIN(LUN_X)
#undef LUN_X

#define LUN_X(n, pi, ci, bytes)                                                     \
  __attribute__((visibility("default")))                                            \
  void n(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) \
  {                                                                                 \
    const uint64_t a[6] = { a0, a1, a2, a3, a4, a5 };                               \
    const uint64_t count = (uint32_t)a[ci];                                         \
    const uint64_t nbytes = count * (bytes);                                        \
    if (!a[pi] || nbytes > LUN_GLQ_MAX_DATA) { lun_glq_now(LUN_GLI_##n, a); return; } \
    lun_glq_push(LUN_GLI_##n, a, (const void *)(uintptr_t)a[pi], (uint32_t)nbytes, pi); \
  }
LUN_GLQ_ARRAY(LUN_X)
#undef LUN_X

/* ---- thread-safe static initialisation ---------------------------------
 *
 * The Itanium C++ ABI's guard: the compiler's inline test reads byte 0 ("1"
 * means initialised) and calls these only when it is clear.  The first thread
 * through takes the right to run the initialiser; every other thread that
 * arrives meanwhile waits for it to finish (or give up) and then sees the
 * finished object.
 *
 * The whole protocol lives in the guard's low 32-bit word, so it needs
 * nothing beyond the bytes the ABI already reserves:
 *   0      not initialised
 *   0x100  being initialised (byte 1, as libc++abi marks it)
 *   0x200  being initialised, with sleepers
 *   1      initialised
 * One compare-and-swap to take it, one exchange to publish; sleepers wait on
 * the word with futex and the publish wakes them.
 */
#define GUARD_BUSY      0x100u
#define GUARD_BUSY_WAIT 0x200u

__attribute__((visibility("default")))
int __cxa_guard_acquire(uint64_t *guard)
{
  uint32_t *g = (uint32_t *)guard;
  uint32_t v = __atomic_load_n(g, __ATOMIC_ACQUIRE);
  for (;;) {
    if (v & 0xffu) return 0;
    if (v == 0u) {
      if (__atomic_compare_exchange_n(g, &v, GUARD_BUSY, 0,
                                      __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE))
        return 1;
      continue;
    }
    if (v == GUARD_BUSY &&
        !__atomic_compare_exchange_n(g, &v, GUARD_BUSY_WAIT, 0,
                                     __ATOMIC_RELAXED, __ATOMIC_ACQUIRE))
      continue;
    raw_futex(g, FUTEX_WAIT_PRIVATE, GUARD_BUSY_WAIT);
    v = __atomic_load_n(g, __ATOMIC_ACQUIRE);
  }
}

__attribute__((visibility("default")))
void __cxa_guard_release(uint64_t *guard)
{
  uint32_t *g = (uint32_t *)guard;
  if (__atomic_exchange_n(g, 1u, __ATOMIC_RELEASE) == GUARD_BUSY_WAIT)
    raw_futex_wake(g, 0x7fffffff);
}

__attribute__((visibility("default")))
void __cxa_guard_abort(uint64_t *guard)
{
  uint32_t *g = (uint32_t *)guard;
  if (__atomic_exchange_n(g, 0u, __ATOMIC_RELEASE) == GUARD_BUSY_WAIT)
    raw_futex_wake(g, 0x7fffffff);
}

/* ---- dlopen, android_dlopen_ext -------------------------------------------
 * bionic's dlopen and android_dlopen_ext are thin wrappers: each calls the
 * dynamic linker's __loader_dlopen / __loader_android_dlopen_ext with the
 * caller's address.  Programs that bypass linker namespaces (libadrenotools,
 * linked into SDL2 here) do not call them: they read the wrapper's machine
 * code, take the target of its first bl, and call that directly.  So these
 * must be code of that shape, not traps, or such a program scans whatever
 * happens to follow the entry point in memory.  The linker itself is the
 * emulator's dlopen service. */
extern void *lunaria_host_dlopen(const char *file, int flags);

__attribute__((noinline, visibility("default")))
void *__loader_dlopen(const char *file, int flags, const void *caller)
{
  (void)caller;
  return lunaria_host_dlopen(file, flags);
}

__attribute__((noinline, visibility("default")))
void *__loader_android_dlopen_ext(const char *file, int flags,
    const void *extinfo, const void *caller)
{
  (void)extinfo;
  (void)caller;
  return lunaria_host_dlopen(file, flags);
}

__attribute__((visibility("default")))
void *dlopen(const char *file, int flags)
{
  void *handle = __loader_dlopen(file, flags, __builtin_return_address(0));
  __asm__ volatile("" ::: "memory");   /* a call, never a tail jump */
  return handle;
}

__attribute__((visibility("default")))
void *android_dlopen_ext(const char *file, int flags, const void *extinfo)
{
  void *handle = __loader_android_dlopen_ext(file, flags, extinfo,
                 __builtin_return_address(0));
  __asm__ volatile("" ::: "memory");
  return handle;
}

#endif /* !LUNARIA_GUEST_SHARED */
#endif /* LUNARIA_LIB_GUEST_C */

#endif /* LUNARIA_GUEST_INIT */

/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#ifndef ARM_H
#define ARM_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <stdlib.h>

/* Per-thread SVC history. */
enum { SVC_HISTORY_SIZE = 2048, SVC_HISTORY_BLOCK = 128 };

/* The enclosing slot already identifies the thread. */
struct svc_event {
  uint32_t svc, lr, r0, raw;
  uint64_t ns;
};

struct svc_history {
  uint64_t written;
  struct svc_event *blocks[SVC_HISTORY_SIZE / SVC_HISTORY_BLOCK];
};

static inline void svc_history_reset(struct svc_history *history)
{
  /* Reuse allocated blocks. Only entries written since reset are visible. */
  history->written=0;
}

static inline void svc_history_push(struct svc_history *history,struct svc_event event)
{
  unsigned index=history->written%SVC_HISTORY_SIZE;
  struct svc_event **block=&history->blocks[index/SVC_HISTORY_BLOCK];
  if (!*block) {
    int saved=errno;
    *block=(struct svc_event *)malloc(SVC_HISTORY_BLOCK*sizeof **block);
    errno=saved;
    if (!*block) return;
  }
  (*block)[index%SVC_HISTORY_BLOCK]=event;
  ++history->written;
}

/* Sequence numbers in [max(0,written-SVC_HISTORY_SIZE),written) are valid. */
static inline const struct svc_event *svc_history_at(const struct svc_history *history,
                                                     uint64_t sequence)
{
  unsigned index=sequence%SVC_HISTORY_SIZE;
  return &history->blocks[index/SVC_HISTORY_BLOCK][index%SVC_HISTORY_BLOCK];
}

/* Both AT_HWCAP and /proc/cpuinfo describe the guest instruction set.
 * The x86-64 backend can translate ARM LSE atomics to locked instructions. */
#define GUEST_A64_BASE_FEATURES "fp asimd evtstrm aes pmull sha1 sha2 crc32"
#if defined(__x86_64__)
#define GUEST_A64_HWCAP UINT64_C(0x81ff)
#define GUEST_A64_CPU_FEATURES GUEST_A64_BASE_FEATURES " atomics lrcpc"
#else
#define GUEST_A64_HWCAP UINT64_C(0x80ff)
#define GUEST_A64_CPU_FEATURES GUEST_A64_BASE_FEATURES " lrcpc"
#endif

/* One bit per 4 KiB page in the 32-bit image window. Readers run inside
 * parallel JIT translation; writers hold the ARM execution lock. Build the
 * replacement privately, then publish complete words, never an empty table.
 * Compiler atomics keep this representation usable from both C and C++. */
#define GUEST_RX_WORDS (UINT32_C(1) << 14)
struct guest_rx_table {
  uint64_t words[GUEST_RX_WORDS];
};

static inline void guest_rx_add(struct guest_rx_table *table,
                                uint32_t lo, uint32_t hi)
{
  if (hi <= lo) return;
  uint32_t first = lo >> 12, last = (hi - 1) >> 12;
  for (uint32_t page = first; page <= last; ++page)
    table->words[page >> 6] |= UINT64_C(1) << (page & 63);
}

static inline void guest_rx_publish(struct guest_rx_table *shared,
                                    const struct guest_rx_table *next)
{
  for (uint32_t i = 0; i < GUEST_RX_WORDS; ++i)
    __atomic_store_n(&shared->words[i], next->words[i], __ATOMIC_RELEASE);
}

static inline int guest_rx_hits(const struct guest_rx_table *shared,
                                uint32_t va, uint32_t length)
{
  if (!length) return 0;
  uint64_t end = (uint64_t)va + length;
  if (end > (UINT64_C(1) << 32)) end = UINT64_C(1) << 32;
  uint32_t first = va >> 12, last = (uint32_t)((end - 1) >> 12);
  uint32_t word = first >> 6, final_word = last >> 6;
  for (; word <= final_word; ++word) {
    uint64_t mask = UINT64_MAX;
    if (word == (first >> 6)) mask &= UINT64_MAX << (first & 63);
    if (word == final_word) mask &= UINT64_MAX >> (63 - (last & 63));
    if (__atomic_load_n(&shared->words[word], __ATOMIC_ACQUIRE) & mask)
      return 1;
  }
  return 0;
}

#ifdef __cplusplus
extern "C" {
#endif

/* Linux initial process stack. All pointers and words use the guest ABI,
 * independent of the host. No output is modified on failure. */
struct guest_stack_aux { uint64_t key,value; };
struct guest_stack_spec {
  unsigned word_bytes;
  size_t argc,envc,auxc;
  const char *const *argv;
  const char *const *envp;
  const struct guest_stack_aux *aux;
  const char *filename;
  const unsigned char *random; /* exactly 16 bytes */
};
int guest_stack_build(void *memory,size_t capacity,uint64_t guest_top,
                       const struct guest_stack_spec *spec,uint64_t *guest_sp);

/* The ARM execution lock.
 *
 * A64 guest code needs no lock: memory is identity-mapped and each guest
 * thread has its own registers, so two of them can run in the JIT at the same
 * time on two host cores.  What cannot run at the same time is the emulator
 * around them — the SVC layer keeps its socket table, thread table, file
 * table, GL state and several hundred other file-scope variables without any
 * synchronisation, because until now exactly one host thread ever touched
 * them.
 *
 * A32 fast stubs also share CUR_TID_VA, so A32 holds the lock across each
 * guest slice and restores that word after blocking SVCs. A64 holds this
 * across everything that leaves guest code. It is the same shape as the
 * bytecode VM's interpreter lock (see
 * dvm_gil_acquire), including the part that matters most — a handler that is
 * about to block gives the lock up first, or one thread waiting on a socket
 * would stop every other guest thread.
 *
 * Recursive: a handler that releases the lock around a blocking call may be
 * nested inside another that already holds it.
 */
void arm_lock_acquire(void);
void arm_lock_release(void);

/* In the child of a host fork(): forget every other thread's hold on, and queue for, the lock. */
void arm_lock_fork_child(void);

/* True when this host thread holds the lock. */
bool arm_lock_held(void);

/* Drop the lock for the duration of a blocking host call.  The return value is
 * the recursion count, which the matching relock restores exactly.  Between
 * the two, this thread must not touch any emulator state. */
unsigned arm_lock_unlock_all(void);
void     arm_lock_relock(unsigned depth);

/* Hand the lock to a thread that is waiting for it, if there is one, and take
 * it back.  For a handler that runs long without blocking. */
void arm_lock_yield(void);

/* Contention on the execution lock, for the [slice] report: wall time with an
 * owner, summed wait over all threads, and the worst single wait (which is
 * read-and-cleared). */
unsigned long long arm_lock_held_ns(void);
unsigned long long arm_lock_wait_ns(void);
unsigned long long arm_lock_max_wait_ns(void);
/* The longest single hold since the last call, and the label of whoever held
 * it (an SVC number, or one of the reserved ARM_LOCK_TAG_* ids). */
unsigned long long arm_lock_max_hold_ns(unsigned *tag_out);

/* Which caller the lock was held *for*.
 *
 * "held 100% of the last 5s" says the emulator is serialised but not by what,
 * and the two candidates — a long SVC handler and the scheduler pass — are
 * fixed in completely different places.  A hold is labelled by the thread that
 * takes it (0 = unlabelled) and the time is charged to that label when the
 * outermost release happens, so the report can name the handler rather than
 * the lock.  One thread-local store per acquire and one relaxed add per
 * release: cheap enough to leave on. */
/* SVC labels occupy 1..4096, the named holders 4097..4100, and a raw syscall
 * gets its own label above those: every `svc #0` shares SVC number 0, so
 * without this the report can only say "svc0 held the lock for 8.7 ms" and
 * never which syscall that was. */
#define ARM_LOCK_TAG_RAW(n) (4160u + ((unsigned)(n) & 511u))
#define ARM_LOCK_TAG_MAX 4672u
/* SVC numbers occupy 0..4095 (see SVC_TIME_MAX), so they are labelled at +1 and
 * 0 stays "unlabelled".  The named holders live above that range. */
#define ARM_LOCK_TAG_SVC(n) ((unsigned)(n) + 1u)
#define ARM_LOCK_TAG_SCHED  4097u   /* a scheduler pass */
#define ARM_LOCK_TAG_SLICE  4098u   /* an engine's slice prologue/epilogue */
#define ARM_LOCK_TAG_CLAIM  4099u   /* a worker looking for a thread to run */
#define ARM_LOCK_TAG_CB     4100u   /* a host-initiated guest callback */
/* Returns the label that was in force, so a nested holder can put it back. */
unsigned arm_lock_tag(unsigned tag);
/* Read-and-clear one label's charged time, for a windowed report. */
unsigned long long arm_lock_tag_take_ns(unsigned tag);

/* True once more than one A64 engine runs guest threads at the same time.
 *
 * The emulator outside guest code is written as a single thread that may be
 * re-entered, not as one that runs concurrently: an SVC handler waits by
 * spinning the scheduler, and the dvm hands its interpreter lock around inside
 * those waits.  Both hold while exactly one engine executes.  Once several do,
 * the same waits have to give the execution lock up instead of spinning while
 * holding it, and that is what this gates — the parallel path, not a fix for
 * anything the sequential one gets wrong.  Set by the ARM side at startup. */
void arm_set_parallel_engines(bool on);

#ifdef __cplusplus
}
#endif
#ifdef __cplusplus
/* ---------------------------------------------------------------------------
 * Shared with the execution paths: the guest virtual-address layout, the SVC
 * numbering, and the handful of helpers that hang off them.  None of it is
 * specific to ARM32 or ARM64 — both dispatch through the same SVC space — so
 * it lives here rather than being duplicated or reached across a translation
 * unit.  C++ because the guest-VA helpers use the standard containers the
 * emulator keeps its maps in; the C part of this header stays C.
 * ------------------------------------------------------------------------ */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include "lunaria_os.h"
#include <unordered_map>
#include <vector>

/* Cached getenv — the literal's address is the cache key.
 *
 * Every engine calls this from inside SVC handlers, so it is on the hot path
 * of the whole emulator: an unlocked unordered_map raced its buckets (the host
 * allocator reported "corrupted size vs. prev_size"), and the shared_mutex
 * that replaced it turned every lookup into a contended atomic on one cache
 * line shared by four engines.
 *
 * A fixed open-addressed table needs neither.  The only mutation is publishing
 * a slot that was empty, the key is a pointer the caller already owns, and two
 * threads racing to insert the same literal both compute the same value from
 * getenv — so a released store of the value before the key, and an acquired
 * load of the key before the value, is the whole of the synchronisation.  It
 * is also plain C apart from the atomics. */
#define LUNARIA_ENV_CACHE_SLOTS 4096u  /* power of two; ~340 distinct names, each literal address is a key, so keep the table sparse (one probe) */
inline std::atomic<const void *> g_env_key[LUNARIA_ENV_CACHE_SLOTS];
inline std::atomic<const char *> g_env_val[LUNARIA_ENV_CACHE_SLOTS];
/* Set once per slot: 0 = not read yet, 1 = value stored. The environment does
 * not change after startup, so a slot is never refilled. */
inline std::atomic<unsigned char> g_env_filled[LUNARIA_ENV_CACHE_SLOTS];
/* Scope guard for the ARM execution lock (src/arm.c).  The lock itself is
 * common C; this is only the C++ convenience for holding it across a block. */
namespace {
struct ArmLockGuard {
  ArmLockGuard()  {
    arm_lock_acquire();
  }
  ~ArmLockGuard() {
    arm_lock_release();
  }
  ArmLockGuard(const ArmLockGuard &) = delete;
  ArmLockGuard &operator=(const ArmLockGuard &) = delete;
};

/* Same, but only when the caller says the lock is needed.  The scheduler holds
 * the lock across its bookkeeping only when guest threads really do run in
 * parallel; with a single engine nothing else is executing and taking it would
 * change the order the emulator has always run in. */
struct ArmLockGuardIf {
  const bool on;
  explicit ArmLockGuardIf(bool want) : on(want) {
    if (on) arm_lock_acquire();
  }
  ~ArmLockGuardIf() {
    if (on) arm_lock_release();
  }
  ArmLockGuardIf(const ArmLockGuardIf &) = delete;
  ArmLockGuardIf &operator=(const ArmLockGuardIf &) = delete;
};

/* The inverse, for the one thing an SVC handler must never do while holding
 * the execution lock: block in a host call.
 *
 * A blocking read(2), poll(2) or connect(2) with the lock held stops every
 * other engine at its next SVC — including the guest thread that was going to
 * write to the pipe this one is reading.  That is a whole-emulator deadlock,
 * not a slow path, and it has to be spelled out at each such call rather than
 * left to the caller to remember. */
struct ArmLockDropped {
  const unsigned depth;
  ArmLockDropped() : depth(arm_lock_unlock_all()) {}
  ~ArmLockDropped() {
    const int error = errno;
    arm_lock_relock(depth);
    errno = error;
  }
  ArmLockDropped(const ArmLockDropped &) = delete;
  ArmLockDropped &operator=(const ArmLockDropped &) = delete;
};
}  // namespace

inline const char *lunaria_env(const char *lit) {
  /* The key is an address, and the addresses of distinct literals differ in
   * their low bits far more than in their high ones. */
  unsigned h = (unsigned)(((uintptr_t)lit >> 4) * 2654435761u);
  for (unsigned probe = 0; probe < LUNARIA_ENV_CACHE_SLOTS; ++probe) {
    const unsigned i = (h + probe) & (LUNARIA_ENV_CACHE_SLOTS - 1u);
    const void *k = g_env_key[i].load(std::memory_order_acquire);
    if (k && k != (const void *)lit) continue;   /* another literal's slot */
    if (!k) {
      /* Claim the slot before filling it: filling first would let the
       * thread that lost the race overwrite the winner's value. */
      const void *expected = nullptr;
      if (!g_env_key[i].compare_exchange_strong(
            expected, (const void *)lit,
            std::memory_order_release, std::memory_order_acquire) &&
          expected != (const void *)lit)
        continue;                           /* somebody else took it */
    }
    if (g_env_filled[i].load(std::memory_order_acquire))
      return g_env_val[i].load(std::memory_order_relaxed);
    const char *v = getenv(lit);   /* two racers store the same value */
    g_env_val[i].store(v, std::memory_order_relaxed);
    g_env_filled[i].store(1, std::memory_order_release);
    return v;
  }
  return getenv(lit);                             /* table full: still right */
}

/* A literal name is looked up once per call site: the answer is a function-local
 * static, so a hot path pays one load and one branch, never a probe. The
 * environment does not change after startup; lunaria_env() above stays for the
 * few callers that walk a table of names. */
#define LUNARIA_ENV(lit) ([]() -> const char * {                 \
    static const char *const lunaria_env_v = lunaria_env(lit);   \
    return lunaria_env_v; }())

// Virtual address layout (32-bit guest VA; A64 relocates tramp/stack).
constexpr uint32_t HEAP_BASE     = 0x50000000u;
inline uint32_t    g_heap_size   = 0x10000000u; /* guest_layout_init */
// A64 fallback mmap arena: upper host-service heap, grows downward.
inline uint32_t    g_small_mmap_top = 0;
/* Carve the small-mmap fallback off the top of the malloc window (arm_exec). */
uint32_t arm_heap_take_top(uint32_t len, uint32_t align_mask);
// Mutable: A64 may relocate tramp/stack and grow primary to 1 GiB.
inline uint32_t THREAD_STACK_BASE = 0x48000000u;
constexpr uint32_t THREAD_STACK_SIZE = 0x00100000u;
constexpr uint32_t MMAP_BASE      = 0x10000000u;
inline uint32_t    MMAP_END       = 0x41000000u;
// Where AArch64 ELF images may live inside the image window.
inline uint32_t A64_IMAGE_BASE = 0x10000u;
inline uint32_t A64_IMAGE_END  = 0x04000000u;
// Unity Dynamic Heap asks for ~512 MiB slabs; success ⇒ exact length.
constexpr uint32_t MMAP_MAX_SINGLE= 0x20001000u; /* 512 MiB + 4K */
inline uint32_t g_mmap_max_single = MMAP_MAX_SINGLE;
constexpr uint32_t MMAP_ALIGN     = 0x10000u;
inline uint32_t g_mmap_next = MMAP_BASE;
inline uint32_t g_mmap2_base = 0x60000000u;
inline uint32_t g_mmap2_end  = 0; /* 0 → exclusive end at 4 GiB */
inline uint32_t g_mmap2_next = 0;
inline bool     g_mmap2_active = false;
using GuestVA = uint64_t;
using BackingOffset = uint32_t;
// A64 guest ptrs: 48-bit lower-half VA; backing store is still 4 GiB.
/* Android arm64 kernels give user space 39 bits of address (7a12345678 and the like); code that packs a
 * pointer into 40 bits, or compares ten-digit addresses, must see the same range here.  0x7000000000 is the
 * lowest address macOS honours as an mmap hint. */
inline GuestVA A64_GUEST_BASE = 0x0000007000000000ull;
constexpr GuestVA A64_GUEST_SIZE = 0x0000000100000000ull;
/* The kernel's own two mappings at the top of the user address space.  Every
 * Linux process has them; a process whose /proc/<pid>/maps has no [vdso] was
 * not built by a kernel.  Nothing executes here -- the guest reaches the
 * clock through its libc, which this emulator answers -- so the addresses
 * only have to be where a 48-bit-VA arm64 kernel puts them. */
constexpr GuestVA A64_VVAR_BASE = 0x00007fffffff9000ull;
constexpr GuestVA A64_VDSO_BASE = 0x00007fffffffd000ull;
// A64: request image window at its guest VA before ArmMemory::init().
inline bool g_a64_identity_arena = false;
inline bool g_a64_arena_identity = false;

inline bool a64_is_guest_va(GuestVA va) {
  return va >= A64_GUEST_BASE && va < A64_GUEST_BASE + A64_GUEST_SIZE;
}
inline GuestVA a64_guest_va(BackingOffset backing) {
  return A64_GUEST_BASE + (GuestVA)backing;
}
/* Dynarmic's callbacks may report an image-window access as its 32-bit
 * backing offset even though the architectural A64 pointer uses the identity
 * arena VA.  Both spellings name the same guest page; VMA lookups must use
 * the architectural spelling stored in g_a64_maps. */
inline GuestVA a64_mapping_va(GuestVA va) {
  return va < A64_GUEST_SIZE ? a64_guest_va((BackingOffset)va) : va;
}
// A64: guest VA usually equals host VA outside the image window.
using A64Mapping = luna_guest_mapping;
// Sorted by lo; disjoint.
inline std::vector<A64Mapping> g_a64_maps;
/* Every guest thread reads this table: the JIT's memory callbacks resolve a
 * high VA through it while guest code runs, which is deliberately outside the
 * ARM execution lock.  A std::vector cannot be walked while another thread
 * inserts or erases — the elements move under the reader.  Writers therefore
 * take this exclusively and readers take it shared; the table is written only
 * by guest mmap/munmap/mprotect, so the shared side is what has to be cheap. */
inline std::shared_mutex g_a64_maps_mu;
/* Bumped on every change so a thread that cached a range which has since been
 * unmapped stops answering "mapped" for it. */
inline std::atomic<uint64_t> g_a64_maps_gen{1};
inline void a64_maps_bump() {
  g_a64_maps_gen.fetch_add(1, std::memory_order_release);
}
inline size_t a64_host_page_size() {
  static const size_t size = luna_os_page_size();
  return size;
}
/* Bumped only when address space is taken *away*.  A cached answer "[lo,hi)
 * is mapped" stays true across an insert or a protection change (neither
 * unmaps a byte), so validating the cache against g_a64_maps_gen threw it
 * away on every mmap and mprotect -- and UE's allocator makes those all
 * through a load, which left every host-side access to a high address paying
 * the reader lock and a binary search. */
inline std::atomic<uint64_t> g_a64_unmap_gen{1};

/* Lookup cache, per thread: a shared global one is itself a race (two readers
 * write the pair non-atomically and a third can see a torn lo/hi that spans
 * an unmapped hole).  Several entries, because a copy has a source and a
 * destination and a single entry ping-pongs between them. */
struct A64RangeCache {
  GuestVA lo = 1, hi = 0;
  uint64_t gen = 0;
  uint64_t host_bias = 0;
};
alignas(64) inline thread_local A64RangeCache t_a64_cache[8];
/* The span answer depends on where the mapping *ends*, which an insert that
 * merges neighbours or an mprotect that splits one changes without unmapping a
 * byte, so it is validated against g_a64_maps_gen (every change) and not the
 * unmap generation above. */
struct A64MappedSpan {
  GuestVA lo, hi;
  uint64_t gen;
  uint32_t prot;
};
/* Keep alternating source/table lookups in one cache line even when
 * their virtual addresses select the same set. */
alignas(64) inline thread_local A64MappedSpan t_a64_span_cache[8][2] = {};

// Caller holds g_a64_maps_mu (either way).
inline const A64Mapping *a64_find_locked(GuestVA va) {
  auto it = std::upper_bound(g_a64_maps.begin(), g_a64_maps.end(), va,
  [](GuestVA v, const A64Mapping &m) {
    return v < m.lo;
  });
  if (it == g_a64_maps.begin()) return nullptr;
  --it;
  return (va >= it->lo && va < it->hi) ? &*it : nullptr;
}

/* Keep the shared lock and binary search off the direct cache hit path. */
__attribute__((noinline))
inline uintptr_t a64_host_address_miss(GuestVA va, size_t len, uint64_t gen,
                                       A64RangeCache &c) {
  for (const A64RangeCache &o : t_a64_cache)
    if (gen == o.gen && va >= o.lo && va < o.hi && len <= o.hi - va) {
      c = o;
      return (uintptr_t)(va + c.host_bias);
    }
  std::shared_lock<std::shared_mutex> lk(g_a64_maps_mu);
  const A64Mapping *m = a64_find_locked(va);
  if (!m) return 0;
  c = {m->lo, m->hi, gen, m->host_bias};
  return len <= c.hi - va ? (uintptr_t)(va + c.host_bias) : 0;
}

inline uintptr_t a64_host_address(GuestVA va, size_t len = 1) {
  va = a64_mapping_va(va);
  const uint64_t gen = g_a64_unmap_gen.load(std::memory_order_acquire);
  A64RangeCache &c = t_a64_cache[(va >> 21) & 7u];
  if (gen == c.gen && va >= c.lo && va < c.hi && len <= c.hi - va)
    return (uintptr_t)(va + c.host_bias);
  return a64_host_address_miss(va, len, gen, c);
}

inline bool a64_mapped(GuestVA va) {
  return a64_host_address(va) != 0;
}

/* Use the full map generation for permissions as well as bounds. Never
 * retain a pointer into the mutable mapping vector after unlocking it. */
inline const A64MappedSpan *a64_cached_span(GuestVA mapped) {
  const uint64_t gen = g_a64_maps_gen.load(std::memory_order_acquire);
  A64MappedSpan *c = t_a64_span_cache[(mapped >> 21) & 7u];
  if (gen == c->gen && mapped >= c->lo && mapped < c->hi) return c;
  if (gen == c[1].gen && mapped >= c[1].lo && mapped < c[1].hi) return c + 1;
  std::shared_lock<std::shared_mutex> lk(g_a64_maps_mu);
  const A64Mapping *m = a64_find_locked(mapped);
  if (!m) return NULL;
  c[1] = c[0];
  c->lo = m->lo;
  c->hi = m->hi;
  c->prot = m->prot;
  c->gen = gen;
  return c;
}

/* Instruction fetch permission is distinct from address validity.  The old
 * high-VA path used a64_mapped() and consequently executed ordinary RW heap
 * pages.  Linux raises an instruction abort for those pages; feeding their
 * bytes to the decoder turns zero-filled data into an endless undefined-
 * instruction fallback instead. */
inline bool a64_executable(GuestVA va) {
  va = a64_mapping_va(va);
  const A64MappedSpan *m = a64_cached_span(va);
  return m && (m->prot & 4u /* PROT_EXEC */) != 0;
}

// Bytes mapped contiguously from `va`, or 0 when `va` itself is unmapped.
inline size_t a64_mapped_span(GuestVA va) {
  const GuestVA mapped = a64_mapping_va(va);
  const A64MappedSpan *c = a64_cached_span(mapped);
  return c ? (size_t)(c->hi - mapped) : 0;
}

/* True when every byte in [va, va+len) has the requested guest permission.
 * The host reserves the whole A64 arena, so host pointer validity is not a
 * substitute for the guest's mmap table.  Walk adjacent entries as Linux
 * does for an access spanning a page/mapping boundary. */
inline int a64_access_fault_for_prot(GuestVA va, size_t len, uint32_t prot, GuestVA *fault) {
  const GuestVA mapped = a64_mapping_va(va);
  *fault = va;
  if (!len || len > UINT64_MAX - mapped) return 1;
  const A64MappedSpan *c = a64_cached_span(mapped);
  if (!c) return 1;
  if (len <= c->hi - mapped) return (c->prot & prot) == prot ? 0 : 2;
  GuestVA bad = mapped;
  std::shared_lock<std::shared_mutex> lk(g_a64_maps_mu);
  const int code = luna_vm_access_fault(g_a64_maps.data(), g_a64_maps.size(),
                                        mapped, len, prot, &bad);
  *fault = va + (bad - mapped);
  return code;
}

inline int a64_access_fault(GuestVA va, size_t len, bool write, GuestVA *fault) {
  return a64_access_fault_for_prot(va, len, write ? 3u : 1u, fault);
}

/* LUNARIA_A64_VMA_TRACE=<hex lo>-<hex hi>: report every insert/remove of a guest mapping that overlaps the
 * range, with the prot, to learn where a region a thread is running in came from or went. */
inline void a64_vma_trace(const char *what, GuestVA lo, GuestVA hi, uint32_t prot) {
  static const char *spec = LUNARIA_ENV("LUNARIA_A64_VMA_TRACE");
  if (!spec) return;
  unsigned long long a = 0, b = 0;
  if (sscanf(spec, "%llx-%llx", &a, &b) != 2 || hi <= a || lo >= b) return;
  fprintf(stderr, "[vma] %s 0x%llx-0x%llx prot=%u\n", what, (unsigned long long)lo, (unsigned long long)hi, prot);
}
inline void a64_map_coalesce(GuestVA lo, GuestVA hi);
inline void a64_map_insert(GuestVA lo, GuestVA hi, uint32_t prot, bool owned,
                           bool file_backed = false, bool shared = false,
                           unsigned backing_handle = 0, uint64_t backing_offset = 0,
                           uint64_t host_bias = 0, uint32_t name_id = 0) {
  a64_vma_trace("insert", lo, hi, prot);
  std::unique_lock<std::shared_mutex> lk(g_a64_maps_mu);
  auto it = std::lower_bound(g_a64_maps.begin(), g_a64_maps.end(), lo,
  [](const A64Mapping &m, GuestVA v) {
    return m.lo < v;
  });
  g_a64_maps.insert(it, A64Mapping{lo, hi, prot, owned, file_backed, shared,
                                  backing_handle, backing_offset, name_id, host_bias});
  a64_map_coalesce(lo, hi);
  a64_maps_bump();
}

/* Declare pages in the 4 GiB image/backing window as part of the guest
 * process address space.
 *
 * ArmMemory::map() is the low-VA equivalent of mmap/brk: callers use it for
 * the libc heap, stacks, TLS, linker images and runtime data.  The host arena
 * happens to be reserved in one piece, but that reservation is not the guest
 * page table.  Keep these declarations in the same table as ordinary A64
 * mmap() ranges so permission checks and signal delivery see one coherent
 * Android address space.
 *
 * Small runtime maps commonly sit inside a range declared during process
 * setup.  Add only holes and coalesce adjacent declarations; blindly
 * inserting them would violate g_a64_maps' sorted/disjoint invariant. */
inline void a64_map_declare_backing(BackingOffset base, uint64_t len,
                                    uint32_t prot = 3u /* R|W */) {
  if (!len) return;
  uint64_t off_lo = (uint64_t)base & ~4095ull;
  uint64_t off_hi = ((uint64_t)base + len + 4095ull) & ~4095ull;
  if (off_hi <= off_lo || off_hi > A64_GUEST_SIZE) return;
  GuestVA lo = a64_guest_va((BackingOffset)off_lo);
  const GuestVA hi = A64_GUEST_BASE + off_hi;

  std::unique_lock<std::shared_mutex> lk(g_a64_maps_mu);
  while (lo < hi) {
    auto it = std::lower_bound(g_a64_maps.begin(), g_a64_maps.end(), lo,
    [](const A64Mapping &m, GuestVA v) {
      return m.lo < v;
    });
    if (it != g_a64_maps.begin()) {
      const A64Mapping &prev = *std::prev(it);
      if (prev.hi > lo) {
        lo = std::min(prev.hi, hi);
        continue;
      }
    }
    if (it != g_a64_maps.end() && it->lo <= lo) {
      lo = std::min(it->hi, hi);
      continue;
    }
    GuestVA gap_hi = it == g_a64_maps.end() ? hi : std::min(hi, it->lo);
    it = g_a64_maps.insert(it, A64Mapping{lo, gap_hi, prot, false, false, false, 0, 0});
    lo = gap_hi;
  }
  for (size_t i = 1; i < g_a64_maps.size();) {
    A64Mapping &a = g_a64_maps[i - 1];
    const A64Mapping &b = g_a64_maps[i];
    if (a.hi == b.lo && a.prot == b.prot && a.owned == b.owned &&
        a.file_backed == b.file_backed && a.shared == b.shared &&
        !a.backing_handle && !b.backing_handle) {
      a.hi = b.hi;
      g_a64_maps.erase(g_a64_maps.begin() + (long)i);
    } else {
      ++i;
    }
  }
  a64_maps_bump();
}

/* A mapping that replaces or removes pages of a loaded image (MAP_FIXED over
 * it, munmap) takes those pages out of the image: /proc/<pid>/maps stops
 * naming the file for them and the code-hook table stops covering them.
 * Defined with g_loaded_regions. */
inline void a64_loaded_regions_unmap(GuestVA lo, GuestVA hi);

inline A64Mapping a64_mapping_slice(A64Mapping mapping, GuestVA lo, GuestVA hi) {
  if (mapping.backing_handle || mapping.file_backed) mapping.backing_offset += lo - mapping.lo;
  mapping.lo = lo;
  mapping.hi = hi;
  return mapping;
}

/* Index of the first mapping that ends above `lo`: everything before it is entirely below. The table is sorted by
 * start and disjoint, so the ends are sorted too. Caller holds g_a64_maps_mu. */
inline size_t a64_first_ending_above(GuestVA lo) {
  return (size_t)(std::partition_point(g_a64_maps.begin(), g_a64_maps.end(),
                                       [lo](const A64Mapping &m) { return m.hi <= lo; }) - g_a64_maps.begin());
}

/* The kernel merges a mapping with its neighbour when nothing but the address tells them apart (same
 * protection, anonymous, same name), so a process that mmaps and mprotects ten thousand 64 KiB blocks
 * shows a few hundred lines in /proc/self/maps, not ten thousand.  Keeping the table the same shape keeps
 * every lookup, split and /proc render proportional to what the process really has mapped.
 * Merges the entries that touch [lo,hi) with their neighbours.  Caller holds g_a64_maps_mu. */
inline bool a64_mapping_mergeable(const A64Mapping &a, const A64Mapping &b) {
  return a.hi == b.lo && a.prot == b.prot && a.owned == b.owned && a.shared == b.shared &&
         !a.file_backed && !b.file_backed && !a.backing_handle && !b.backing_handle &&
         !a.host_bias && !b.host_bias &&
         a.name_id == b.name_id;
}
inline void a64_map_coalesce(GuestVA lo, GuestVA hi) {
  size_t i = a64_first_ending_above(lo);
  if (i) --i;
  while (i + 1 < g_a64_maps.size() && g_a64_maps[i].lo <= hi) {
    if (a64_mapping_mergeable(g_a64_maps[i], g_a64_maps[i + 1])) {
      g_a64_maps[i].hi = g_a64_maps[i + 1].hi;
      g_a64_maps.erase(g_a64_maps.begin() + (long)i + 1);
    } else {
      ++i;
    }
  }
}

// Drop [lo,hi) from the table, splitting/trimming entries as needed.
inline bool a64_map_remove(GuestVA lo, GuestVA hi, bool release,
                           bool keep_backing = false) {
  a64_vma_trace("remove", lo, hi, 0);
  a64_loaded_regions_unmap(lo, hi);
  std::unique_lock<std::shared_mutex> lk(g_a64_maps_mu);
  bool removed_exec = false;
  const GuestVA page = a64_host_page_size();
  std::vector<std::pair<GuestVA, GuestVA>> released;
  for (size_t i = a64_first_ending_above(lo); i < g_a64_maps.size();) {
    A64Mapping &m = g_a64_maps[i];
    if (m.lo >= hi) break;
    if (m.hi <= lo) {
      ++i;
      continue;
    }
    removed_exec |= (m.prot & 4u) != 0;
    GuestVA clo = std::max(m.lo, lo), chi = std::min(m.hi, hi);
    if (release && m.owned) {
      if (page <= 4096u)
        luna_os_release((void *)clo, (size_t)(chi - clo));
      else {
        const GuestVA begin = clo & ~(page - 1);
        const GuestVA end = (chi + page - 1) & ~(page - 1);
        if (!released.empty() && released.back().second >= begin)
          released.back().second = std::max(end, released.back().second);
        else
          released.emplace_back(begin, end);
      }
    }
    bool head = m.lo < clo, tail = m.hi > chi;
    if (head && tail) {
      A64Mapping right = a64_mapping_slice(m, chi, m.hi);
      m.hi = clo;
      g_a64_maps.insert(g_a64_maps.begin() + (long)i + 1, right);
      i += 2;
    } else if (head) {
      m.hi = clo;
      ++i;
    } else if (tail) {
      m = a64_mapping_slice(m, chi, m.hi);
      ++i;
    } else {
      const unsigned handle = m.backing_handle;
      g_a64_maps.erase(g_a64_maps.begin() + (long)i);
      if (handle && !keep_backing &&
          std::none_of(g_a64_maps.begin(), g_a64_maps.end(),
                       [handle](const A64Mapping &entry) {
                         return entry.backing_handle == handle;
                       }))
        luna_fd_close((int)(handle - 1));
    }
  }
  /* A host page cannot be released while any guest subpage still owns it.
   * Release contiguous empty host pages in one call, not one syscall per page. */
  for (const auto &range : released) {
    luna_vm_release_empty(g_a64_maps.data(), g_a64_maps.size(),
                          range.first, range.second, page, luna_os_release);
  }
  g_a64_unmap_gen.fetch_add(1, std::memory_order_release);
  a64_maps_bump();
  return removed_exec;
}

// Record a guest mprotect over [lo,hi).
inline int a64_map_set_prot(GuestVA lo, GuestVA hi, uint32_t prot, bool *code_changed) {
  if ((lo & 4095u) || hi <= lo) {
    errno = EINVAL;
    return -1;
  }
  lo = a64_mapping_va(lo);
  hi = a64_mapping_va(hi - 1) + 1;
  std::unique_lock<std::shared_mutex> lk(g_a64_maps_mu);
  bool changed = false;
  for (GuestVA cursor = lo; cursor < hi;) {
    const A64Mapping *m = a64_find_locked(cursor);
    if (!m || m->host_bias) {
      errno = m ? EACCES : ENOMEM;
      return -1;
    }
    changed |= m->prot != prot;
    cursor = std::min(hi, m->hi);
  }
  if (!a64_is_guest_va(lo)) {
    if (luna_vm_protect_host(g_a64_maps.data(), g_a64_maps.size(), lo, hi,
                             prot, a64_host_page_size(), luna_os_protect))
      return -1;
  }
  if (!changed) return 0;
  for (size_t i = a64_first_ending_above(lo); i < g_a64_maps.size(); ++i) {
    A64Mapping &m = g_a64_maps[i];
    if (m.lo >= hi) break;
    if (m.hi <= lo || m.prot == prot) continue;
    *code_changed |= ((m.prot | prot) & LUNA_PROT_EXEC) != 0;
    GuestVA clo = std::max(m.lo, lo), chi = std::min(m.hi, hi);
    if (m.lo == clo && m.hi == chi) {
      m.prot = prot;
      continue;
    }
    const A64Mapping head = a64_mapping_slice(m, m.lo, clo);
    const A64Mapping tail = a64_mapping_slice(m, chi, m.hi);
    m = a64_mapping_slice(m, clo, chi);
    m.prot = prot;
    if (tail.hi > tail.lo) g_a64_maps.insert(g_a64_maps.begin() + (long)i + 1, tail);
    if (head.hi > head.lo) {
      g_a64_maps.insert(g_a64_maps.begin() + (long)i, head);
      ++i;
    }
  }
  a64_map_coalesce(lo, hi);
  a64_maps_bump();
  return 0;
}

/* Names given to anonymous memory with prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, ...).  A mapping keeps the
 * index; 0 is "no name".  The table only grows: a process uses a few dozen distinct names. */
inline std::vector<std::string> g_a64_vma_names{std::string()};
inline uint32_t a64_vma_name_id(const char *name) {
  std::unique_lock<std::shared_mutex> lk(g_a64_maps_mu);
  for (uint32_t i = 1; i < g_a64_vma_names.size(); ++i)
    if (g_a64_vma_names[i] == name) return i;
  g_a64_vma_names.emplace_back(name);
  return (uint32_t)g_a64_vma_names.size() - 1u;
}
/* The kernel's rules for PR_SET_VMA_ANON_NAME over [lo,hi): page-aligned start, every page mapped (ENOMEM),
 * only anonymous memory (EBADF).  Returns 0 or -1 with errno. */
inline int a64_map_set_name(GuestVA lo, GuestVA hi, uint32_t name_id) {
  if ((lo & 4095u) || hi <= lo) {
    errno = EINVAL;
    return -1;
  }
  lo = a64_mapping_va(lo);
  hi = a64_mapping_va(hi - 1) + 1;
  std::unique_lock<std::shared_mutex> lk(g_a64_maps_mu);
  for (GuestVA cursor = lo; cursor < hi;) {
    const A64Mapping *m = a64_find_locked(cursor);
    if (!m) {
      errno = ENOMEM;
      return -1;
    }
    if (m->file_backed) {
      errno = EBADF;
      return -1;
    }
    cursor = std::min(hi, m->hi);
  }
  for (size_t i = a64_first_ending_above(lo); i < g_a64_maps.size(); ++i) {
    A64Mapping &m = g_a64_maps[i];
    if (m.lo >= hi) break;
    if (m.hi <= lo || m.name_id == name_id) continue;
    const GuestVA clo = std::max(m.lo, lo), chi = std::min(m.hi, hi);
    if (m.lo == clo && m.hi == chi) {
      m.name_id = name_id;
      continue;
    }
    const A64Mapping head = a64_mapping_slice(m, m.lo, clo);
    const A64Mapping tail = a64_mapping_slice(m, chi, m.hi);
    m = a64_mapping_slice(m, clo, chi);
    m.name_id = name_id;
    if (tail.hi > tail.lo) g_a64_maps.insert(g_a64_maps.begin() + (long)i + 1, tail);
    if (head.hi > head.lo) {
      g_a64_maps.insert(g_a64_maps.begin() + (long)i, head);
      ++i;
    }
  }
  a64_map_coalesce(lo, hi);
  a64_maps_bump();
  return 0;
}

// Guest VA is host VA, so a mapping must never land inside the image window.
inline bool a64_va_usable(void *p, uint64_t len) {
  if (!p) return false;
  uint64_t lo = (uint64_t)p, hi = lo + len;
  if (lo < A64_GUEST_SIZE || hi < lo) return false;
  if (lo < A64_GUEST_BASE + A64_GUEST_SIZE && hi > A64_GUEST_BASE) return false;
  // Must stay inside the AArch64 lower-half canonical range (52-bit VA).
  if (hi > 0x0010000000000000ull) return false;
  return true;
}

/* The mmap area lies below the image window (and so below the main stack, which is the window's top): the kernel
 * puts the stack above every mapping, and a reader walking /proc/self/maps up to the stack must see them all.
 * The highest gap of at least `len` bytes between the top of the mmap area and its floor, as Linux's top-down
 * allocator picks it (vm_unmapped_area): an address freed by munmap is found again here. 0 if there is none. */
inline GuestVA a64_topdown_gap(uint64_t len, GuestVA kTop = 0x6f00000000ull,
                               GuestVA kFloor = 0x5000000000ull) {
  len = (len + 0xffffull) & ~0xffffull;
  std::shared_lock<std::shared_mutex> lk(g_a64_maps_mu);
  GuestVA cur = kTop;
  size_t i = (size_t)(std::lower_bound(g_a64_maps.begin(), g_a64_maps.end(), kTop,
                      [](const A64Mapping &m, GuestVA v) { return m.lo < v; }) - g_a64_maps.begin());
  while (i > 0) {
    const A64Mapping &m = g_a64_maps[i - 1];
    if (m.hi <= kFloor) break;
    if (m.hi < cur) {
      const GuestVA lo = std::max<GuestVA>(m.hi, kFloor);
      const GuestVA cand = (cur - len) & ~0xffffull;
      if (cur >= len && cand >= lo) return cand;
    }
    cur = std::min<GuestVA>(cur, m.lo);
    --i;
  }
  const GuestVA cand = cur >= len ? (cur - len) & ~0xffffull : 0;
  return cand >= kFloor ? cand : 0;
}

// Reserve `len` bytes of 64-bit guest VA backed by real host pages.
inline GuestVA a64_va_map(GuestVA hint, uint64_t len, uint32_t prot,
                          bool fixed = false, bool shared = false) {
  len = (len + 4095ull) & ~4095ull;
  if (!len) return 0;
  void *want = nullptr;
  const bool image_fixed = fixed && hint &&
                           (hint < A64_GUEST_SIZE || a64_is_guest_va(hint));
  if (image_fixed) {
    const GuestVA canonical = a64_mapping_va(hint);
    if (!(hint & 4095ull) && len <= A64_GUEST_BASE + A64_GUEST_SIZE - canonical)
      want = (void *)canonical;
  } else if (hint && !a64_is_guest_va(hint) && hint >= A64_GUEST_SIZE &&
             !(hint & 4095ull) && hint + len >= hint &&
             hint + len <= 0x0010000000000000ull)
    want = (void *)hint;
  if (fixed && !want) {
    errno = EINVAL;
    return 0;
  }
  /* A kernel places an address-less mmap top-down under the top of the 39-bit user space (0x7f........), in the
   * highest gap that fits -- so an address freed by munmap is the next one handed out for a mapping of that size.
   * The host's own choice (0x1........ on macOS, in the heap's neighbourhood) is an address no Android process
   * ever sees, and code that checks where its mappings are (or takes a freed address to be reused) will notice.
   * Hint the same place; the host may still answer elsewhere. */
  if (!want && !fixed) {
    const GuestVA at = a64_topdown_gap(len);
    if (at) want = (void *)at;
  }
  /* Android exposes 4 KiB pages while Apple Silicon uses 16 KiB host
   * pages.  Scudo reserves a large PROT_NONE span and commits 4 KiB-aligned
   * subranges with MAP_FIXED; asking Darwin to mmap such a subrange fails
   * with EINVAL when it is not host-page aligned.  Our anonymous reserve is
   * deliberately host-RW already, so replacing a wholly mapped guest range
   * is represented by zeroing it and changing the guest VMA metadata. */
#ifdef __APPLE__
  bool reuse_anon = false;
  bool replaces_file_granule = false;
  if (fixed && a64_host_page_size() > 4096u) {
    std::shared_lock<std::shared_mutex> lk(g_a64_maps_mu);
    reuse_anon = luna_vm_private_anonymous_span(g_a64_maps.data(), g_a64_maps.size(),
                                        (GuestVA)want, (GuestVA)want + len);
    const size_t page = a64_host_page_size();
    const GuestVA first = (GuestVA)want & ~(page - 1u);
    const GuestVA end = ((GuestVA)want + len + page - 1u) & ~(page - 1u);
    for (const A64Mapping &m : g_a64_maps) {
      if (m.hi <= first) continue;
      if (m.lo >= end) break;
      if (m.file_backed || m.shared) {
        replaces_file_granule = true;
        break;
      }
    }
  }
  if (reuse_anon && !shared) {
    memset(want, 0, (size_t)len);
    a64_map_remove((GuestVA)want, (GuestVA)want + len, /*release=*/false);
    a64_map_insert((GuestVA)want, (GuestVA)want + len, prot, /*owned=*/true);
    return image_fixed ? hint : (GuestVA)want;
  }
  /* A native fixed replacement must not destroy neighboring guest
   * subpages. File-backed partial host granules need separate backing
   * translation; until implemented, leave the old mapping intact. */
  if (fixed && replaces_file_granule &&
      (((GuestVA)want | len) & (a64_host_page_size() - 1u))) {
    errno = EINVAL;
    return 0;
  }
#endif
#ifdef _WIN32
  /* The fixed image arena is one host reservation.  A guest MAP_FIXED
   * replacement still has to replace the guest VMA and loaded-image metadata
   * even though Windows cannot VirtualAlloc over a committed slice.  Commit
   * reserved pages, zero the replaced range, and publish the new protection
   * only after the host operation succeeds. */
  if (fixed && image_fixed) {
    const GuestVA lo = (GuestVA)want;
    const GuestVA hi = lo + len;
    if (luna_os_protect(want, (size_t)len,
                        LUNA_PROT_READ | LUNA_PROT_WRITE) != 0) {
      if (!luna_os_map_anon(want, (size_t)len, /*replace=*/true, shared))
        return 0;
    }
    memset(want, 0, (size_t)len);
    if (luna_os_protect(want, (size_t)len, prot) != 0) {
      luna_os_protect(want, (size_t)len,
                      LUNA_PROT_READ | LUNA_PROT_WRITE);
      errno = EACCES;
      return 0;
    }
    a64_map_remove(lo, hi, /*release=*/false);
    a64_map_insert(lo, hi, prot, /*owned=*/true, /*file_backed=*/false,
                   shared, 0, 0, 0);
    return hint;
  }
  /* VirtualAlloc cannot replace part of a committed allocation. Guest allocators
   * reserve an arena and then MAP_FIXED over a slice. Reuse the backing only
   * when the guest owns the entire slice and every mapping is anonymous. */
  if (fixed && !image_fixed && !shared) {
    const GuestVA lo = (GuestVA)want, hi = lo + len;
    GuestVA cursor = lo;
    {
      std::shared_lock<std::shared_mutex> lk(g_a64_maps_mu);
      while (cursor < hi) {
        const A64Mapping *mapping = a64_find_locked(cursor);
        if (!mapping || !mapping->owned || mapping->file_backed || mapping->shared) break;
        cursor = std::min(hi, mapping->hi);
      }
    }
    if (cursor == hi) {
      if (luna_os_protect(want, (size_t)len, LUNA_PROT_READ | LUNA_PROT_WRITE)) {
        errno = EACCES;
        return 0;
      }
      memset(want, 0, (size_t)len);
      a64_map_remove(lo, hi, /*release=*/false);
      a64_map_insert(lo, hi, prot, /*owned=*/true);
      return lo;
    }
  }
#endif
  int backing = -1;
#ifdef __linux__
  if (shared) {
    /* A named descriptor lets a separately started emulator map the same
     * shmem object. Keep its size fixed, as with Linux shared anonymous mmap. */
    backing = luna_os_shm_create("lunaria-shared-anonymous", (size_t)len);
    if (backing < 0) return 0;
  }
#endif
  const auto map = [&](void *address, bool replace) {
    if (backing < 0)
      return luna_os_map_anon(address, (size_t)len, replace, shared);
    return luna_os_map_file_flags(address, (size_t)len, LUNA_PROT_READ | LUNA_PROT_WRITE,
                                 LUNA_MAP_SHARED | LUNA_MAP_NORESERVE |
                                 (replace ? LUNA_MAP_FIXED : 0), backing, 0);
  };
  void *p = map(want, fixed);
  if (fixed && p != want) {
    if (p) luna_os_release(p, (size_t)len);
    if (backing >= 0) luna_fd_close(backing);
    return 0;
  }
  if (!(image_fixed && p == want) && !a64_va_usable(p, len)) {
    if (fixed) {
      if (p) luna_os_release(p, (size_t)len);
      if (backing >= 0) luna_fd_close(backing);
      return 0;
    }
    // Landed in the image window (or an unusable hint).
    void *bad = p;
    p = (want || p) ? map(nullptr, false) : nullptr;
    if (bad) luna_os_release(bad, (size_t)len);
    if (!a64_va_usable(p, len)) {
      if (p) luna_os_release(p, (size_t)len);
      if (backing >= 0) luna_fd_close(backing);
      return 0;
    }
  }
  if (fixed)
    a64_map_remove((GuestVA)p, (GuestVA)p + len, /*release=*/false);
  a64_map_insert((GuestVA)p, (GuestVA)p + len, prot, /*owned=*/true,
                 /*file_backed=*/false, shared,
                 backing < 0 ? 0u : (unsigned)backing + 1u);
  return image_fixed ? hint : (GuestVA)p;
}

/* The files behind file mappings, by host path and inode.  As the kernel's vm_file does, a mapping
 * keeps the name its file had when it was mapped, also after the file is unlinked.  Entry 0 is "no
 * file"; the table only grows. */
struct A64MapFile { std::string path; uint64_t inode; };
inline std::vector<A64MapFile> g_a64_map_files{A64MapFile{}};
inline uint32_t a64_map_file_id(int fd) {
  char path[4096];
  luna_file_info info;
  if (luna_file_fd_info(fd, &info) != 0 ||
      luna_os_fd_path(fd, path, sizeof path) != 0) return 0;
  const size_t n = strlen(path);
  if (n > 10 && !strcmp(path + n - 10, " (deleted)")) path[n - 10] = '\0';   /* maps adds it itself */
  std::unique_lock<std::shared_mutex> lk(g_a64_maps_mu);
  for (size_t i = g_a64_map_files.size(); --i;)
    if (g_a64_map_files[i].inode == info.inode && g_a64_map_files[i].path == path) return (uint32_t)i;
  g_a64_map_files.push_back({path, (uint64_t)info.inode});
  return (uint32_t)g_a64_map_files.size() - 1u;
}

/* File-backed mmap: guest VA == host VA, so this is a real host mmap of the
 * file, not an anonymous reservation that is then filled with pread.
 *
 * The copy path was the emulator pretending to have mmap.  A UE title maps
 * its pak files this way; copying hundreds of megabytes (or gigabytes) inside
 * the SVC — while holding the execution lock — is why the title→world
 * transition crawled while a phone, which only installs a VMA, is instant. */
inline GuestVA a64_va_mmap_file(GuestVA hint, uint64_t len, uint32_t prot,
                                int map_flags, int fd, int64_t off) {
  len = (len + 4095ull) & ~4095ull;
  if (!len || fd < 0) return 0;
  /* The guest's pages are 4 KiB; the host's may be 16 KiB, and a file offset the guest
   * aligned to 4 KiB then cannot be handed to the host's mmap as it is.  Map from the host
   * page the offset falls in and give the guest the address of the byte it asked for; the
   * host pages before it stay mapped but belong to no guest mapping.  (A MAP_FIXED request
   * has an address of its own to honour and is refused, as before.) */
  {
    const uint64_t hp = a64_host_page_size();
    const uint64_t delta = hp > 4096 ? (uint64_t)off & (hp - 1) : 0;
    if (delta && !(map_flags & (LUNA_MAP_FIXED | LUNA_MAP_NOREPLACE))) {
      const GuestVA base = a64_va_mmap_file(0, len + delta, prot, map_flags, fd, off - (int64_t)delta);
      if (!base) return 0;
      a64_map_remove(base, base + delta, /*release=*/false, /*keep_backing=*/true);
      return base + delta;
    }
  }
  int host_prot = (int)(prot & (LUNA_PROT_READ | LUNA_PROT_WRITE | LUNA_PROT_EXEC));
  if (!(map_flags & (LUNA_MAP_SHARED | LUNA_MAP_PRIVATE)))
    map_flags |= LUNA_MAP_PRIVATE;
  map_flags |= LUNA_MAP_NORESERVE;

  bool fixed = (map_flags & (LUNA_MAP_FIXED | LUNA_MAP_NOREPLACE)) != 0;
  void *want = nullptr;
  if (hint && !a64_is_guest_va(hint) && hint >= A64_GUEST_SIZE &&
      !(hint & 4095ull) && hint + len <= 0x0010000000000000ull)
    want = (void *)hint;
  const bool shared = (map_flags & LUNA_MAP_SHARED) != 0;
  if (!want && !fixed) want = (void *)a64_topdown_gap(len);
  /* Retain the backing before mmap can replace an existing range. The
   * mapping must remain reproducible after the guest closes its fd. */
  /* Android limits an app to 32768 descriptors. Keep ours above that, so
   * many mapped files do not push the guest's own numbers up (select()). */
  int backing = -1;
  if (shared) {
    backing = luna_fd_dup(fd, 32768, 1);
    if (backing < 0) backing = luna_fd_dup(fd, 0, 1);
  }
  if (shared && backing < 0) return 0;
  /* Native MAP_FIXED performs replacement after validating the request.
   * Removing the old mapping first would also remove it on EACCES/error. */
  void *p = luna_os_map_file_flags(want, (size_t)len, host_prot, map_flags, fd, (uint64_t)off);
  if (!a64_va_usable(p, len) || (fixed && want && p != want)) {
    void *bad = p;
    if (fixed) {
      const int error = p ? EEXIST : errno;
      if (bad) luna_os_release(bad, (size_t)len);
      if (backing >= 0) luna_fd_close(backing);
      errno = error;
      return 0;
    }
    int retry = map_flags & ~(LUNA_MAP_FIXED | LUNA_MAP_NOREPLACE);
    p = luna_os_map_file_flags(nullptr, (size_t)len, host_prot, retry, fd, (uint64_t)off);
    const int error = p ? ENOMEM : errno;
    if (bad && bad != p) luna_os_release(bad, (size_t)len);
    if (!a64_va_usable(p, len)) {
      if (p) luna_os_release(p, (size_t)len);
      if (backing >= 0) luna_fd_close(backing);
      errno = error;
      return 0;
    }
  }
  if (fixed && !(map_flags & LUNA_MAP_NOREPLACE))
    a64_map_remove((GuestVA)p, (GuestVA)p + len, /*release=*/false);
  a64_map_insert((GuestVA)p, (GuestVA)p + len, prot, /*owned=*/true,
                 /*file_backed=*/true, shared,
                 backing < 0 ? 0u : (unsigned)backing + 1u, (uint64_t)off, 0, a64_map_file_id(fd));
  return (GuestVA)p;
}

/* The SVC register file is 64 bits wide on both JITs, so an A64 pointer is
 * handed to a handler as itself.  (It used to be squeezed into a 32-bit slot
 * through an interned 64 KiB "pointer token", which truncated every jlong and
 * broke any handler that did arithmetic across a segment boundary.) */

/* What A32 guest mmap() has handed out, with its current protection.  One
 * table for mmap/munmap/mprotect and /proc/self/maps; changes are made under
 * the ARM execution lock, so it needs none of its own.  g_a32_vma_gen lets
 * the maps renderer know when its cached text is stale. */
inline struct luna_vma_table g_a32_vmas = {};
/* Protection the guest has set on library image pages with mprotect().  The
 * image's ELF permissions (g_loaded_regions) steer the translator and stay
 * as loaded; this is only what the guest is told it did. */
inline struct luna_vma_table g_a32_image_prot = {};
inline uint64_t g_a32_vma_gen = 0;
inline void a32_vma_map(uint64_t lo, uint64_t hi, bool set, uint32_t prot,
                        bool file_backed = false) {
  luna_vma_map(&g_a32_vmas, lo, hi, set, prot, file_backed);
  ++g_a32_vma_gen;
}

// Successful anon mmap slabs [lo,hi).
struct MmapSlab {
  uint32_t lo, hi;
};
inline std::vector<MmapSlab> g_mmap_slabs;
// PROT_NONE anon bytes reserved.
inline uint64_t g_mmap_prot_none_bytes = 0;

/* True once the process is running a 64-bit guest.  Set before
 * guest_layout_init(), which sizes the heap differently for the two. */
inline bool g_guest_proc_arm64 = false;

inline bool mmap_prot_none_budget_ok(uint32_t len) {
  // PROT_NONE consumes guest VA, not committed RAM.
  uint64_t mmap2_end = g_mmap2_end ? (uint64_t)g_mmap2_end : 0x100000000ull;
  uint64_t budget = (uint64_t)(MMAP_END - MMAP_BASE) +
                    (mmap2_end - (uint64_t)g_mmap2_base);
  if (!g_guest_proc_arm64) budget += g_heap_size;
  if (g_mmap_prot_none_bytes + (uint64_t)len <= budget)
    return true;
  static int n = 0;
  if (n++ < 8)
    fprintf(stderr, "[mmap] MAP_FAILED PROT_NONE len=%u: reserved=%lluMB budget=%lluMB "
                    "(VA reserve cap)\n",
            len, (unsigned long long)(g_mmap_prot_none_bytes >> 20),
            (unsigned long long)(budget >> 20));
  return false;
}

#define HEAP_SIZE  (g_heap_size)
#define MMAP2_BASE (g_mmap2_base)
inline uint64_t mmap2_end_excl(void) {
  return g_mmap2_end ? (uint64_t)g_mmap2_end : 0x100000000ull;
}

inline void guest_layout_init(void) {
  static bool once = false;
  if (once) return;
  once = true;
  uint32_t m2b = lunaria_env_u32("LUNARIA_MMAP2_BASE", 0);
  uint32_t m2e = lunaria_env_u32("LUNARIA_MMAP2_END", 0);

  /* malloc grows upward and overflow mmap grows downward in one arena.
   * Reserve the available guest VA for both; touching pages, rather than
   * this reservation, consumes host RAM. A separate fixed malloc quota
   * would return ENOMEM while most of the process's VA remained unused. */
  const uint32_t heap_window_top = m2b ? (uint32_t)m2b : 0xF0000000u;
  const long window_mb = (long)((heap_window_top - HEAP_BASE) >> 20);
  const long max_mb = window_mb;
  long heap_mb = lunaria_env_long("LUNARIA_HEAP_MB", window_mb);
  if (heap_mb < 64) heap_mb = 64;
  if (heap_mb > max_mb) heap_mb = max_mb;
  g_heap_size = (uint32_t)heap_mb * 1024u * 1024u;
  uint32_t heap_end = HEAP_BASE + g_heap_size;
  g_small_mmap_top = heap_end;
  g_mmap2_base = m2b ? (uint32_t)m2b
                 : ((heap_end + 0xfffffu) & ~0xfffffu);
  g_mmap2_end  = m2e ? (uint32_t)m2e : 0u;
  if (g_mmap2_base < heap_end + 0x1000u)
    g_mmap2_base = (heap_end + 0xfffffu) & ~0xfffffu;
  fprintf(stderr, "[mem] layout heap=[%08x,%08x) mmap2=[%08x,%llx) "
                  "report total=%ldMB avail=%ldMB "
                  "(LUNARIA_MEM_TOTAL_MB / LUNARIA_HEAP_MB / LUNARIA_MMAP2_*)\n",
          HEAP_BASE, HEAP_BASE + g_heap_size, g_mmap2_base,
          (unsigned long long)mmap2_end_excl(),
          lunaria_mem_total_mb(), lunaria_mem_avail_mb());
}

// Image-window offset of a guest VA, for the code paths that still reason in 32-bit backing offsets (RX guards.
inline uint32_t a64_canon_va(uint64_t va) {
  if (a64_is_guest_va(va)) return (uint32_t)(va - A64_GUEST_BASE);
  if (va < A64_GUEST_SIZE) return (uint32_t)va; /* bare offset from A32 paths */
  return 0;
}

// size_t / count args: A64 W-ops zero-extend.
inline size_t a64_buf_len(uint64_t x) {
  return (x >> 32) ? (size_t)(uint32_t)x : (size_t)x;
}

/* The guest's main process id (its thread-group leader's tid).  A process on a device gets
 * a different pid every time it is started, and software relies on it: a packer keeps a
 * "who unpacked me" record in the app's private directory and treats a record naming the
 * current pid as its own process's, so a pid fixed across launches makes the record a
 * previous run left look current.  Chosen once per launch, in the range app processes get
 * (zygote's children).  Libraries are loaded, and their mappings owned by this pid, before
 * guest_process_identity_init runs; a child VM's identity (LUNARIA_GUEST_TID_BASE)
 * overwrites it there. */
inline uint32_t &guest_pid_base_ref()
{
  static uint32_t pid = [] {
    uint64_t seed = (uint64_t)time(nullptr) * 2654435761u +
                    (uint64_t)std::chrono::steady_clock::now().time_since_epoch().count();
    seed ^= seed >> 15;
    return 5000u + (uint32_t)(seed % 25000u);
  }();
  return pid;
}
// Guest library regions, recorded by load_elf.
/* One PT_LOAD of a mapped image, as /proc/<pid>/maps has to describe it.
 * `file_off` is the page-aligned file offset the region maps: a device's maps
 * names it per line, and every segment of a library claiming offset 0 is not
 * a state the kernel can produce. */
struct LoadedRegion {
  uint32_t lo, hi;
  uint32_t flags;
  uint64_t file_off;
  uint32_t file_hi; /* full pages beyond this boundary are anonymous BSS */
  std::string path;
  /* Captured while the loader still owns the fd.  A mapped ELF may be
   * unlinked later; Linux keeps its inode in maps and suffixes the name with
   * " (deleted)" rather than turning it into a named 00:00/inode-0 map. */
  uint64_t backing_inode = 0;
  /* Linux mappings belong to an mm/process.  The emulator has one backing
   * arena, but procfs must never expose an exec child image in its parent. */
  uint32_t process_pid = guest_pid_base_ref(); /* initial Android app process */
  /* PT_GNU_RELRO inside this segment: the linker makes it read-only once relocation is done,
   * and maps shows it as r--p between the segment's file-backed halves.  Zero when none. */
  uint32_t relro_lo = 0, relro_hi = 0;
};
inline std::vector<LoadedRegion> g_loaded_regions;
inline std::shared_mutex g_loaded_regions_mu;
uint32_t a64_current_guest_pid(void);

inline std::vector<LoadedRegion> a64_loaded_regions_snapshot(uint32_t process_pid)
{
  std::shared_lock<std::shared_mutex> lk(g_loaded_regions_mu);
  std::vector<LoadedRegion> out;
  out.reserve(g_loaded_regions.size());
  for (const LoadedRegion &r : g_loaded_regions)
    if (r.process_pid == process_pid) out.push_back(r);
  return out;
}

// Process-wide ABI selector used by synthetic /proc files.

// Program-header metadata exposed through dl_iterate_phdr.
struct ModulePhdr {
  GuestVA load_bias;
  GuestVA name_va;
  GuestVA phdr_va;
  uint16_t phnum;
  bool is_64;
  uint32_t process_pid = guest_pid_base_ref();
};
inline std::vector<ModulePhdr> g_module_phdrs;

inline void warn_unknown_reloc(const char *abi, uint32_t type,
                               const char *symbol) {
  static std::map<std::string, unsigned> counts;
  std::string key = std::string(abi ? abi : "?") + ":" +
                    std::to_string(type) + ":" +
                    (symbol && *symbol ? symbol : "<none>");
  unsigned n = ++counts[key];
  if (n <= 4)
    fprintf(stderr, "[%s] unknown reloc type=%u symbol=%s occurrence=%u\n",
            abi ? abi : "reloc", type,
            symbol && *symbol ? symbol : "<none>", n);
}

// Mono rejects corlib unless the path sits under .../Managed/mono/2.0/.
inline void mono_rewrite_corlib_path(std::string &path) {
  const char *needle = "/Managed/mscorlib.dll";
  size_t pos = path.find(needle);
  if (pos != std::string::npos && path.find("/mono/") == std::string::npos)
    path.replace(pos, strlen(needle), "/Managed/mono/2.0/mscorlib.dll");
}

// Bump-allocate a guest mmap region of `raw_len` bytes (before page-rounding).
// Freed guest VA ranges, kept sorted, coalesced and MMAP_ALIGN-aligned.
inline std::vector<MmapSlab> g_mmap_freelist;

inline void mmap_free_insert(uint32_t lo, uint32_t hi) {
  // Only whole aligned blocks go back: mmap_bump hands out MMAP_ALIGN-aligned addresses and callers rely on that.
  lo = (uint32_t)(((uint64_t)lo + MMAP_ALIGN - 1u) & ~(uint64_t)(MMAP_ALIGN - 1u));
  hi &= ~(MMAP_ALIGN - 1u);
  if (hi <= lo) return;
  auto it = std::lower_bound(g_mmap_freelist.begin(), g_mmap_freelist.end(), lo,
  [](const MmapSlab &s, uint32_t v) {
    return s.lo < v;
  });
  it = g_mmap_freelist.insert(it, MmapSlab{lo, hi});
  if (it != g_mmap_freelist.begin()) {
    auto prev = std::prev(it);
    if (prev->hi >= it->lo) {
      prev->hi = std::max(prev->hi, it->hi);
      it = std::prev(g_mmap_freelist.erase(it));
    }
  }
  for (auto nxt = std::next(it);
       nxt != g_mmap_freelist.end() && nxt->lo <= it->hi;
       nxt = std::next(it)) {
    it->hi = std::max(it->hi, nxt->hi);
    g_mmap_freelist.erase(nxt);
  }
}

// First fit.
inline uint32_t mmap_free_take(uint32_t len) {
  for (auto it = g_mmap_freelist.begin(); it != g_mmap_freelist.end(); ++it) {
    if ((uint64_t)it->hi - it->lo < len) continue;
    uint32_t addr = it->lo;
    uint64_t next = ((uint64_t)addr + len + MMAP_ALIGN - 1u) &
                    ~(uint64_t)(MMAP_ALIGN - 1u);
    if (next >= it->hi) g_mmap_freelist.erase(it);
    else it->lo = (uint32_t)next;
    if (LUNARIA_ENV("LUNARIA_TRACE_MMAP"))
      fprintf(stderr, "[mmap] reuse %08x len=%u (%zu free ranges left)\n",
              addr, len, g_mmap_freelist.size());
    return addr;
  }
  return ~0u;
}

inline uint32_t mmap_bump(uint32_t raw_len) {
  uint32_t len = (raw_len + 4095u) & ~4095u;
  if (len == 0 || len > g_mmap_max_single) {
    static int cap = 0;
    if (cap++ < 4)
      fprintf(stderr, "[mmap] reject len=%u > cap=%u\n", len, g_mmap_max_single);
    return ~0u;
  }

  // Recycled space first — otherwise the bump pointers walk off the end of both arenas and never come back.
  if (uint32_t reuse = mmap_free_take(len); reuse != ~0u) return reuse;

  const uint32_t process_pid = a64_current_guest_pid();
  auto bump_in = [&](uint32_t &next, uint64_t arena_end) -> uint32_t {
    std::shared_lock<std::shared_mutex> region_lk(g_loaded_regions_mu);
    for (int spins = 0; spins < 64; ++spins) {
      if ((uint64_t)next + len > arena_end) return ~0u;
      uint32_t addr = next;
      uint64_t end64 = (uint64_t)addr + len;
      bool hit = false;
      for (const auto &r : g_loaded_regions) {
        if (r.process_pid != process_pid) continue;
        if (addr < r.hi && end64 > r.lo) {
          uint32_t skip = (r.hi + MMAP_ALIGN - 1u) & ~(MMAP_ALIGN - 1u);
          if (skip <= next) return ~0u;
          static int logged = 0;
          if (logged++ < 8)
            fprintf(stderr, "[mmap] skip lib overlap [%08x,%llx) ∩ [%08x,%08x) → next=%08x\n",
                    addr, (unsigned long long)end64, r.lo, r.hi, skip);
          next = skip;
          hit = true;
          break;
        }
      }
      if (hit) continue;
      // Advance with uint64 math — uint32 (addr+len) wraps at 4 GiB and used to reset next to 0.
      uint64_t n64 = (end64 + MMAP_ALIGN - 1u) & ~(uint64_t)(MMAP_ALIGN - 1u);
      if (n64 >= arena_end || n64 > 0xffffffffull)
        next = 0xffffffffu;
      else
        next = (uint32_t)n64;
      return addr;
    }
    return ~0u;
  };

  uint32_t addr = bump_in(g_mmap_next, MMAP_END);
  if (addr != ~0u) return addr;

  if (!g_mmap2_active) {
    g_mmap2_active = true;
    g_mmap2_next = MMAP2_BASE;
    fprintf(stderr, "[mmap] primary arena exhausted (next=%08x); activating "
                    "secondary [%08x,%llx)\n", g_mmap_next, MMAP2_BASE,
            (unsigned long long)mmap2_end_excl());
  } else if (g_mmap2_next == 0) {
    // Exhausted / corrupted bump ptr — do not rewind to BASE.
    static int rewind = 0;
    if (rewind++ < 4)
      fprintf(stderr, "[mmap] secondary bump exhausted (next=0), refusing rewind\n");
    return ~0u;
  }
  addr = bump_in(g_mmap2_next, mmap2_end_excl());
  if (addr == ~0u && (!g_guest_proc_arm64 || len <= 0x01000000u) && g_small_mmap_top) {
    // Overflow mappings share the unused malloc arena. The heap lock
    // moves its limit downward without crossing live allocations.
    uint32_t next = arm_heap_take_top(len, MMAP_ALIGN - 1u);
    if (next) {
      static int fb = 0;
      if (fb++ < 16)
        fprintf(stderr, "[mmap] shared heap arena len=%u -> %08x\n", len, next);
      return next;
    }
  }
  if (addr == ~0u) {
    static int oom = 0;
    if (oom++ < 8)
      fprintf(stderr, "[mmap] MAP_FAILED len=%u primary_next=%08x secondary_next=%08x\n",
              len, g_mmap_next, g_mmap2_next);
  }
  return addr;
}

// Linux mmap: prefer exact `len`.
// allow_split=false: return ~0u if exact size unavailable (overflow mmap).
inline uint32_t mmap_bump_exact(uint32_t raw_len, uint32_t *out_len = nullptr,
                                bool allow_split = true) {
  uint32_t want = (raw_len + 4095u) & ~4095u;
  if (want == 0) return ~0u;
  if (want > g_mmap_max_single) {
    static int cap = 0;
    if (cap++ < 8)
      fprintf(stderr, "[mmap] MAP_FAILED len=%u > max_single=%u\n",
              want, g_mmap_max_single);
    return ~0u;
  }
  uint32_t addr = mmap_bump(want);
  if (addr != ~0u) {
    if (out_len) *out_len = want;
    g_mmap_slabs.push_back({addr, addr + want});
    return addr;
  }
  // Never short-map a large reservation.
  if (!allow_split || want > 0x10000000u)
    return ~0u;
  uint32_t try_len = want;
  for (int i = 0; i < 16 && try_len >= 0x10000u; ++i) {
    try_len >>= 1;
    try_len &= ~4095u;
    if (!try_len) break;
    addr = mmap_bump(try_len);
    if (addr != ~0u) {
      // Report requested size to caller bookkeeping that updates r1.
      if (out_len) *out_len = want;
      g_mmap_slabs.push_back({addr, addr + try_len});
      static int split = 0;
      if (split++ < 8)
        fprintf(stderr, "[mmap] split request %u → %u at %08x\n",
                want, try_len, addr);
      return addr;
    }
  }
  return ~0u;
}

inline struct guest_rx_table g_rx_pages = {};
inline void guest_rx_bounds_refresh_locked(void) {
  struct guest_rx_table next = {};
  for (const auto &r : g_loaded_regions) {
    if (!(r.flags & 1u) || (r.flags & 2u)) continue; /* need X, not W */
    guest_rx_add(&next, r.lo, r.hi);
  }
  guest_rx_publish(&g_rx_pages, &next);
}

inline void guest_rx_bounds_refresh(void) {
  std::unique_lock<std::shared_mutex> lk(g_loaded_regions_mu);
  guest_rx_bounds_refresh_locked();
}

inline void a64_loaded_regions_unmap(GuestVA lo, GuestVA hi) {
  if (lo < A64_GUEST_BASE || lo >= A64_GUEST_BASE + A64_GUEST_SIZE || hi <= lo)
    return;
  const uint64_t cut_lo = lo - A64_GUEST_BASE;
  const uint64_t cut_hi = std::min<uint64_t>(hi - A64_GUEST_BASE, A64_GUEST_SIZE);
  const uint32_t process_pid = a64_current_guest_pid();
  bool changed = false;
  std::unique_lock<std::shared_mutex> lk(g_loaded_regions_mu);
  for (size_t i = 0; i < g_loaded_regions.size();) {
    LoadedRegion r = g_loaded_regions[i];
    if (r.process_pid != process_pid || r.hi <= cut_lo || r.lo >= cut_hi) {
      ++i;
      continue;
    }
    changed = true;
    const bool head = r.lo < cut_lo, tail = r.hi > cut_hi;
    if (head && tail) {
      LoadedRegion t = r;
      t.lo = (uint32_t)cut_hi;
      t.file_off += t.lo - r.lo;
      g_loaded_regions[i].hi = (uint32_t)cut_lo;
      g_loaded_regions.insert(g_loaded_regions.begin() + (long)i + 1, t);
      i += 2;
    } else if (head) {
      g_loaded_regions[i].hi = (uint32_t)cut_lo;
      ++i;
    } else if (tail) {
      g_loaded_regions[i].file_off += cut_hi - r.lo;
      g_loaded_regions[i].lo = (uint32_t)cut_hi;
      ++i;
    } else {
      g_loaded_regions.erase(g_loaded_regions.begin() + (long)i);
    }
  }
  if (changed) guest_rx_bounds_refresh_locked();
}

// True if [va, va+n) overlaps any loaded RX (PF_X and not PF_W) segment.
inline bool guest_range_hits_rx(uint32_t va, uint32_t n) {
  return guest_rx_hits(&g_rx_pages, va, n) != 0;
}

// True if [va, va+n) overlaps any recorded PT_LOAD (code or data).
inline bool guest_range_hits_loaded(uint32_t va, uint32_t n) {
  if (!n) return false;
  uint64_t end = (uint64_t)va + n;
  if (end > 0x100000000ull) end = 0x100000000ull;
  const uint32_t process_pid = a64_current_guest_pid();
  std::shared_lock<std::shared_mutex> lk(g_loaded_regions_mu);
  for (const auto &r : g_loaded_regions) {
    if (r.process_pid != process_pid) continue;
    if (va < r.hi && end > r.lo) return true;
  }
  return false;
}
// sbrk / brk arena for Boehm GC's GC_scratch_alloc().
constexpr uint32_t BRK_BASE = 0x04000000u;
inline uint32_t           BRK_END  = 0x10000000u;
inline uint32_t g_brk = BRK_BASE;

inline uint32_t TRAMP_BASE    = 0x41000000u;
inline uint32_t JNI_TBL_BASE  = 0x41010000u; /* JNINativeInterface[229] */
inline uint32_t JVM_TBL_BASE  = 0x41011000u; /* JNIInvokeInterface[8] (A32) */
inline uint32_t ENV_SLOT_BASE = 0x41012000u; /* holds JNI_TBL_BASE (A32) */
inline uint32_t VM_SLOT_BASE  = 0x41012008u; /* holds JVM_TBL_BASE (A32) */
// A64: JNI table still at JNI_TBL_BASE but with 8-byte slots; JVM table moves to ENV_SLOT VA.
inline uint32_t JNI_TBL64_BASE  = 0x41010000u;
inline uint32_t JVM_TBL64_BASE  = 0x41012000u;
inline uint32_t ENV_SLOT64_BASE = 0x41012100u;
inline uint32_t VM_SLOT64_BASE  = 0x41012108u;
inline uint32_t STR_SCRATCH   = 0x41013000u; /* 4KB scratch for strings */
inline uint32_t LIBC_DATA     = 0x41014000u; /* 4KB libc data globals */
inline uint32_t LIBC_PAGE_SIZE  = 0x41014000u; /* = 4096 word */
inline uint32_t LIBC_PAGE_SHIFT = 0x41014004u;
inline uint32_t LIBC_PAGE_MASK  = 0x41014008u;
inline uint32_t MJIV_CACHE      = 0x41014020u;
inline uint32_t MJIV_ENTRY_MARK = 0x41014024u;
inline uint32_t MJIV_RUNTIME_VER = 0x41014028u;
inline uint32_t MONO_EMPTY_STR     = 0x4101402cu;
inline uint32_t LIBC_CTYPE_TAB     = 0x41014300u;
inline uint32_t LIBC_TOLOWER_TAB   = 0x41014400u;
inline uint32_t LIBC_TOUPPER_TAB   = 0x41014700u;
/* LP64 ctype pointer variables (see the table setup in arm_exec.cpp) */
inline uint32_t LIBC_CTYPE_PTR     = 0x41014200u;
inline uint32_t LIBC_TOLOWER_PTR   = 0x41014208u;
inline uint32_t LIBC_TOUPPER_PTR   = 0x41014210u;
inline uint32_t g_reloc_data_start = 0; /* per-library .data start for data_start/__data_start */

// tiny ARM stub that does nothing and returns r0=0.
inline uint32_t NOOP_RET0      = 0x41014100u;
// Fixed guest data the loader synthesises for data-only imports.
/* Separate from LIBC_DATA: tzset writes tzname at +0x100, which must
 * never overwrite NOOP_RET0 (or environment strings overwrite ctype). */
inline uint32_t MISC_DATA     = 0x41015000u;
inline uint32_t SL_PAGE_BASE  = 0x41016000u;
inline uint32_t misc_sl_iid(void)     {
  return MISC_DATA + 0x000u;
}
inline uint32_t misc_sl_iid_end(void) {
  return MISC_DATA + 0x100u;
}
/* tzname is `char *tzname[2]`, and the two strings have to live somewhere the
 * guest can read: the array itself at +0x100, the abbreviations after it.
 * `timezone` (long) and `daylight` (int) are separate objects in bionic, so
 * they get separate words -- one address for both meant a write to either
 * changed the other. */
inline uint32_t misc_tzname(void)     {
  return MISC_DATA + 0x100u;
}
inline uint32_t misc_tzname_str(int i) {
  return MISC_DATA + 0x120u + (uint32_t)i * 0x20u;
}
inline uint32_t misc_tzvars(void)     {
  return MISC_DATA + 0x180u;
}
inline uint32_t misc_daylight(void)   {
  return MISC_DATA + 0x190u;
}
inline uint32_t misc_stdio(void)      {
  return MISC_DATA + 0x200u;
}
inline uint32_t misc_environ(void)    {
  return MISC_DATA + 0x300u;
}
/* getopt(3) process state.  Between daylight and the stack-guard cookie.
 * optarg is a pointer; the ints follow.  Defaults match bionic: optind=1,
 * opterr=1, optopt=0, optarg=NULL. */
inline uint32_t misc_optarg(void)     {
  return MISC_DATA + 0x1A0u;
}
inline uint32_t misc_optind(void)     {
  return MISC_DATA + 0x1A8u;
}
inline uint32_t misc_opterr(void)     {
  return MISC_DATA + 0x1ACu;
}
inline uint32_t misc_optopt(void)     {
  return MISC_DATA + 0x1B0u;
}
/* __stack_chk_guard is a *variable* the compiled guest reads directly (the
 * prologue copies it onto the stack, the epilogue compares).  Binding it to a
 * code trampoline handed out the address of an instruction as the guard
 * value; it happened to compare equal, but the whole point of the cookie is
 * that it is unpredictable.  Give it a word of real entropy instead. */
inline uint32_t misc_stack_guard(void) {
  return MISC_DATA + 0x1C0u;
}
/* bionic's `__progname` is a `const char *` variable, and the libraries that
 * import it read the pointer cell directly, so it has to be real data with its
 * string beside it.  libc_init_common points it at argv[0]; AppRuntime::setArgv0
 * then overwrites that very buffer with the app's process name, so in an app
 * process __progname is the process name (the same text as /proc/self/cmdline),
 * never "app_process".  The string area is the tail of the page. */
inline uint32_t misc_progname(void)     {
  return MISC_DATA + 0x1D0u;
}
inline uint32_t misc_progname_str(void) {
  return MISC_DATA + 0xF00u;
}
inline constexpr uint32_t MISC_PROGNAME_MAX = 0x100u;
/* The AThermalManager AThermal_acquireManager() hands out.  The object is
 * opaque to the guest — the thermal calls only pass the pointer back — but it
 * has to be an address in guest memory, not an arbitrary token, so a caller
 * that stores it beside other pointers or compares it with one is not looking
 * at something that could never be mapped. */
inline uint32_t misc_athermal(void)    {
  return MISC_DATA + 0x1E0u;
}
// glGetString/eglQueryString ring (8 × 8 KiB) — see stash_gl_c_string().
inline uint32_t GL_STR_RING_BASE = 0x41020000u;
constexpr uint32_t GL_STR_RING_SLOTS = 8u;
constexpr uint32_t GL_STR_RING_SLOT  = 8192u; /* GL_EXTENSIONS can exceed 4 KiB */
constexpr uint32_t GL_STR_RING_SIZE  = GL_STR_RING_SLOTS * GL_STR_RING_SLOT;
// Per-thread guest TLS pages (tpidr_el0), one 4 KiB page per guest tid.
inline uint32_t TLS_WINDOW_BASE = 0x41030000u;
inline uint32_t TLS_WINDOW_END  = 0x41040000u;
inline uint32_t STACK_BASE    = 0x42000000u;
inline uint32_t STACK_SIZE    = 0x05000000u;  /* 80MB */
inline uint32_t SENTINEL_ADDR = 0x43000000u;
inline uint32_t CB_STACK_BASE = 0x47700000u;
/* One window per concurrent outermost callback — the stack of the thread the
 * host borrowed to make the call.  A callback nested inside it (native ->
 * Java -> native, the ordinary JNI shape) runs on that same stack below the
 * caller's SP, exactly as it does on a device; it has no window of its own.
 * So the depth is bounded by stack and by CB_MAX_DEPTH (one callback JIT per
 * level, since a dynarmic Jit cannot be re-entered), not by address layout.
 * The old layout gave every level its own 512 KiB window and allowed two, and
 * the third level of an everyday JNI chain was dropped with its result left
 * at zero. */
constexpr uint32_t CB_STACK_SIZE = 0x00100000u;
constexpr int      CB_MAX_DEPTH  = 16;
/* A guest callback needs a JIT, an exclusive-monitor id and a guest stack,
 * and none of the three may be shared with a callback running at the same
 * time.  Nest depth alone was enough while one host thread ran all guest code;
 * with the engine pool and the dvm's own Java threads several host threads
 * reach call_guest_abi() at once, and sharing by depth then puts two of them
 * inside one dynarmic Jit (which asserts !is_executing) on one guest stack.
 *
 * Stack windows are a freelist of CB_MAX_SLOTS entries: claimed for the
 * duration of an outermost callback and released on return.  Holding them
 * for the life of every host thread that ever called once exhausted the
 * pool (8) under Cross Worlds — further callbacks were skipped, and the
 * anti-tamper thread that lost its signal sat in a Java retry loop that
 * pinned the interpreter lock for seconds at a time.
 *
 * Exclusive-monitor ids are per host thread, not per callback JIT; see
 * EXCL_ID_PE below. */
constexpr int      CB_MAX_SLOTS  = 16;           /* concurrent stack windows */
/* How many of those slots the guest address space actually has stack windows
 * for; the layout functions below set it from the room they have. */
inline int         g_cb_slots    = 4;
inline uint32_t cb_stack_base(int slot) {
  return CB_STACK_BASE + (uint32_t)slot * CB_STACK_SIZE;
}

/* Exclusive-monitor processor ids.
 *
 * A reservation belongs to the processing element that took it, and this
 * emulator's processing elements are the host threads that run guest code:
 * an engine, or any host thread that enters a guest callback.  Several JITs
 * live on one such thread (the engine's, plus one callback JIT per nest depth
 * for A32 and A64), but only one of them executes at a time, and a nested one
 * clobbering the outer one's reservation is precisely what a real PE does
 * when an exception handler uses LL/SC: the outer STXR fails and the guest's
 * retry loop takes it from there.  So the id belongs to the host thread, not
 * to the JIT object.
 *
 * The count is not just memory.  dynarmic emits one inline compare-and-clear
 * per *other* processor at every store-exclusive, and its out-of-line path
 * scans the whole table under one global spin lock.  Giving every possible
 * callback thread two ids per nest depth sized this monitor at 266 — 265
 * compares over 33 cache lines on every STXR, and UE4 takes a reservation on
 * every refcount.  One id per host thread that can run guest code is both the
 * architecturally right model and two orders of magnitude cheaper. */
/* Pooled engines plus the ones host threads that are not in the pool build for
 * themselves (callbacks nest one JIT per depth).  With the pump and its
 * workers taking up to 8 of them, a cap of 8 left the pump itself without an
 * engine once the others had been built, and a guest thread that owns GL (which
 * can only run there) was then never scheduled again.  Each needs an
 * exclusive-monitor id, so this stays within EXCL_PE_MAX. */
constexpr int      A64_ENGINE_MAX = 12;
constexpr int      EXCL_PE_MAX    = 14;  /* host threads that run guest code */
enum : size_t {
  EXCL_ID_MAIN  = 0,
  EXCL_ID_AUX   = 1,
  EXCL_ID_PE    = 2,
  EXCL_ID_COUNT = EXCL_ID_PE + EXCL_PE_MAX,
};

// A64: tramp/stack below MMAP_BASE so primary holds 2×512 MiB exact slabs and secondary 5× → 7 exact 512 MiB (A64 Unity.
inline void guest_va_layout_arm64(void) {
  // Ask ArmMemory::init() for the image window at A64_GUEST_BASE.
  g_a64_identity_arena = true;
  BRK_END           = 0x0A000000u;
  TRAMP_BASE        = 0x0A000000u;
  JNI_TBL_BASE      = 0x0A010000u;
  JVM_TBL_BASE      = 0x0A011000u;
  ENV_SLOT_BASE     = 0x0A012000u;
  VM_SLOT_BASE      = 0x0A012008u;
  JNI_TBL64_BASE    = JNI_TBL_BASE;
  JVM_TBL64_BASE    = 0x0A012000u;
  ENV_SLOT64_BASE   = 0x0A012100u;
  VM_SLOT64_BASE    = 0x0A012108u;
  STR_SCRATCH       = 0x0A013000u;
  LIBC_DATA         = 0x0A014000u;
  LIBC_PAGE_SIZE    = LIBC_DATA + 0x00u;
  LIBC_PAGE_SHIFT   = LIBC_DATA + 0x04u;
  LIBC_PAGE_MASK    = LIBC_DATA + 0x08u;
  MJIV_CACHE        = LIBC_DATA + 0x20u;
  MJIV_ENTRY_MARK   = LIBC_DATA + 0x24u;
  MJIV_RUNTIME_VER  = LIBC_DATA + 0x28u;
  MONO_EMPTY_STR    = LIBC_DATA + 0x2cu;
  LIBC_CTYPE_TAB    = LIBC_DATA + 0x300u;
  LIBC_TOLOWER_TAB  = LIBC_DATA + 0x400u;
  LIBC_TOUPPER_TAB  = LIBC_DATA + 0x700u;
  LIBC_CTYPE_PTR    = LIBC_DATA + 0x200u;
  LIBC_TOLOWER_PTR  = LIBC_DATA + 0x208u;
  LIBC_TOUPPER_PTR  = LIBC_DATA + 0x210u;
  NOOP_RET0         = LIBC_DATA + 0x100u;
  // The SL_IID/tzname/stdio page and the OpenSL ES vtable page keep their A32 addresses (0x41014000 / 0x41016000) by.
  MISC_DATA         = 0x0A015000u;
  SL_PAGE_BASE      = 0x0A016000u; /* 8 KiB: 64-bit OpenSL ES vtables */
  /* DETOUR64_STUB_BASE occupies 0x0A018000.  The next two windows must not
   * overlap each other: the GL string ring is written by host code on every
   * glGetString, so any thread whose TLS page landed inside it had its
   * stack-guard word (tpidr_el0+0x28) overwritten with extension-string
   * bytes — the next __stack_chk_fail aborted the process. */
  GL_STR_RING_BASE  = 0x0A020000u;              /* .. 0x0A030000 */
  TLS_WINDOW_BASE   = 0x0A030000u;              /* .. STACK_BASE  */
  /* Two pages per A64 thread, including bionic's negative TLS slot. */
  TLS_WINDOW_END    = 0x0A200000u;
  STACK_BASE        = TLS_WINDOW_END;
  STACK_SIZE        = 0x03000000u; /* 48 MiB */
  /* CB_MAX_SLOTS concurrent stacks x 1 MiB = 16 MiB. */
  /* The callback windows are the stacks the guest's threads run on, the main thread's among them, and
   * they end the window: the main stack is the highest mapping of the process, as the kernel places it
   * (everything else, mmap area and package APKs included, is at a lower address). */
  CB_STACK_BASE     = 0xFF000000u; /* .. 0x100000000 */
  g_cb_slots        = CB_MAX_SLOTS;
  SENTINEL_ADDR     = 0x0E200000u; /* must not alias CB nest stacks */
  /* 0x0E300000: 8 KiB fast sync stubs, then 4 KiB pthread and callback code. */
  /* 0x0F000000..0x0F040000: RX host-call code (arm_exec.cpp). */
  // Guest thread stacks: [0x40000000, HEAP_BASE) — 256 MiB, i.
  THREAD_STACK_BASE = 0x40000000u;
  // ELF images: [0x10000000,0x50000000).
  A64_IMAGE_BASE    = MMAP_BASE;         /* 0x10000000 */
  A64_IMAGE_END     = THREAD_STACK_BASE; /* 0x40000000 — 768 MiB of images */
  MMAP_END          = MMAP_BASE;   /* primary arena disabled (see above) */
  g_mmap_next       = MMAP_BASE;
  // Guest mmap now lives in the real 64-bit address space, so the image window only has to hold code.
  luna_os_setenv("LUNARIA_MMAP2_BASE", "0xF0000000", 0);
  luna_os_setenv("LUNARIA_MMAP2_END", "0xFF000000", 0);
  fprintf(stderr, "[mem] a64 VA: tramp=%08x stack=%08x mmap=[%08x,%08x) "
                  "heap=%08x\n",
          TRAMP_BASE, STACK_BASE, MMAP_BASE, MMAP_END, HEAP_BASE);
}

// MMU-ish: shrink a libc write to stay out of RX .
inline uint32_t guest_clamp_write_n(uint32_t dst, uint32_t n) {
  if (!n) return 0;
  if ((uint64_t)dst + n > 0x100000000ull)
    n = (uint32_t)(0x100000000ull - dst);
  if (!n) return 0;
  uint64_t end = (uint64_t)dst + n;
  {
    const uint32_t process_pid = a64_current_guest_pid();
    std::shared_lock<std::shared_mutex> region_lk(g_loaded_regions_mu);
    for (const auto &r : g_loaded_regions) {
      if (!(r.flags & 1u) || (r.flags & 2u)) continue; /* X and not W */
      if (r.process_pid != process_pid) continue;
      if (dst >= r.lo && dst < r.hi)
        return 0; /* starts in RX */
      if (dst < r.lo && end > r.lo) {
        n = r.lo - dst;
        end = (uint64_t)dst + n;
      }
    }
  }
  // Tramp/JNI only — main/thread stacks are at STACK_BASE+.
  if (dst < TRAMP_BASE && end > TRAMP_BASE) {
    n = TRAMP_BASE - dst;
    end = (uint64_t)dst + n;
  }
  if (dst >= TRAMP_BASE && dst < STACK_BASE) {
    return 0;
  }
  // Do NOT clamp libc writes to mmap slab size (Unity Dynamic Heap bookkeeping).
  (void)g_mmap_slabs;
  return n;
}

// A clean return lands the guest PC on the (non-executable) SENTINEL page.
inline bool pc_in_sentinel(uint32_t pc) {
  uint32_t p = pc & ~1u;
  return p >= SENTINEL_ADDR && p < SENTINEL_ADDR + 0x1000u;
}
inline bool pc_in_sentinel(GuestVA pc) {
  return pc_in_sentinel(a64_canon_va(pc));
}


#include "svc_ids.h"

constexpr uint32_t ICALL_PROBE_STUB_BASE   = 0x4100e800u;
inline uint32_t g_icall_probe_next = ICALL_PROBE_STUB_BASE;
inline uint32_t g_icall_probe_count = 0;
inline const char *g_icall_probe_names[NUM_ICALL_PROBES] = {};
inline uint8_t g_icall_probe_kind[NUM_ICALL_PROBES] = {};
inline uint32_t g_mono_add_icall_real = 0;

/* Which SVC a JNINativeInterface slot dispatches to.  Identity up to 221;
 * beyond that the historical numbering is four short, so name every slot. */
constexpr uint32_t jni_vtable_svc(uint32_t slot) {
  switch (slot) {
  case 222:
    return SVC_JNI_GET_PRIM_CRITICAL;
  case 223:
    return SVC_JNI_REL_PRIM_CRITICAL;
  case 224:
    return SVC_JNI_GET_STR_CRITICAL;
  case 225:
    return SVC_JNI_REL_STR_CRITICAL;
  case 226:
    return 222u;   /* NewWeakGlobalRef    */
  case 227:
    return 223u;   /* DeleteWeakGlobalRef */
  case 228:
    return 224u;   /* ExceptionCheck      */
  case 229:
    return SVC_JNI_NEW_DIRECT_BB;
  case 230:
    return SVC_JNI_DIRECT_BB_ADDR;
  case 231:
    return SVC_JNI_DIRECT_BB_CAP;
  case 232:
    return SVC_JNI_OBJECT_REF_TYPE;
  default:
    return slot;
  }
}

// OpenSL ES fake object page.
// Everything here is measured in *guest pointer words*, not bytes.
constexpr uint32_t SL_VT_OBJECT     = 0u;   /* slot index; 16 slots each */
constexpr uint32_t SL_VT_ENGINE     = 16u;
constexpr uint32_t SL_VT_PLAY       = 32u;
constexpr uint32_t SL_VT_BUFQ       = 48u;
constexpr uint32_t SL_VT_VOLUME     = 56u;
constexpr uint32_t SL_VT_ANDROIDCFG = 72u;
constexpr uint32_t SL_VT_SLOTS      = 128u; /* the vtables */
constexpr uint32_t SL_INST_WORDS    = 8u;   /* per instance */
// Instance words: [0]=vtable [1]=kind [2]=bufq callback [3]=callback context [4]=owning object.
enum : uint32_t { SL_KIND_ENGINE = 1, SL_KIND_OUTMIX, SL_KIND_PLAYER };
/* Live objects made by the engine (players and output mixes): object -> kind.  Android allows
 * MAX_INSTANCE (32) of them per engine at a time. */
inline std::map<uint32_t, uint32_t> g_sl_objects;
// SL_IID_* data symbol address → interface name (filled as they are resolved).
inline std::map<uint32_t, std::string> g_sl_iid_names;

constexpr uint32_t TRAMP_STRIDE     = 8u; /* ARM32: SVC #n + BX LR */

// dlsym'd-but-unimplemented symbols: slot i lives at trampoline index SVC_TRAMP_TOTAL + i and executes svc.
inline std::vector<std::string> g_unknown_sym_names;
inline std::map<std::string, uint32_t> g_unknown_sym_slot;
/* What that slot's stub answers, and whether it is a shared "return 0/-1"
 * template rather than a symbol nobody has heard of.  Both are per slot so the
 * stub can name itself when it is *called*: which functions were bound is a
 * property of the binary, which ones the run actually reached is a property of
 * the run, and only the second explains a wrong answer the guest acted on. */
inline std::vector<int32_t> g_unknown_sym_ret;
inline std::vector<uint8_t> g_unknown_sym_is_template;

constexpr uint32_t JVM_SLOT_RESERVED0  = 0;
constexpr uint32_t JVM_SLOT_RESERVED1  = 1;
constexpr uint32_t JVM_SLOT_RESERVED2  = 2;
constexpr uint32_t JVM_SLOT_DESTROY    = 3;
constexpr uint32_t JVM_SLOT_ATTACH     = 4;
constexpr uint32_t JVM_SLOT_DETACH     = 5;
constexpr uint32_t JVM_SLOT_GETENV     = 6;
constexpr uint32_t JVM_SLOT_ATTACH_DA  = 7;
constexpr uint32_t JVM_SLOT_COUNT      = 8;
#endif /* __cplusplus */

#endif /* ARM_H */

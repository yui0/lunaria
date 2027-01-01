/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "arm.h"
#include "lunaria_os.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "luna_vm.h"

/* The lock is handed out in the order it was asked for.
 *
 * Fairness is not a nicety here.  Every caller that waits for something the
 * emulator has yet to produce does it by giving the lock up and taking it
 * again — a guest thread spinning on a condition another thread will satisfy,
 * the scheduler between the threads of a pass.  With an unfair lock the thread
 * that just released it is the one already running, so it wins the race back
 * every time and the thread it is waiting for never gets in: the wait loop
 * spins forever while making perfect forward progress by its own reckoning.
 *
 * The queue is explicit rather than a ticket counter over a shared condvar.
 * A shared condvar has to be broadcast on every release — only one waiter can
 * hold the next ticket, so with N engines each hand-off woke N-1 threads that
 * immediately went back to sleep.  With one condvar per waiter the releaser
 * signals exactly the thread whose turn it is, and the lock is handed over
 * without that thread having to win anything.
 *
 * Recursion depth lives in a thread-local, so the two operations on the hot
 * path that do not change the owner — a recursive acquire and asking whether
 * this thread holds it — need no mutex at all. */
/* A hand-off to a thread that is already asleep costs a futex wake, a trip
 * through the kernel scheduler and the wake-up latency of the sleeper: tens of
 * microseconds, and with several engines asking for the lock thousands of times a
 * second that was a quarter of the process's CPU.  Most holds are far shorter
 * than that (an SVC does a few microseconds of work), so a waiter spins on its own
 * flag for a short while first; the releaser sets the flag and only enters the
 * kernel for a waiter that really did go to sleep.  The order of the queue, and
 * so the fairness argument above, is unchanged: the lock still goes to the head
 * waiter and to nobody else. */
#define ARM_LOCK_SPIN_NS 15000ull
static int g_spin_ok = -1;         /* spinning only helps with a core to spare */

static inline void arm_cpu_relax(void)
{
#if defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#elif defined(__aarch64__)
  __asm__ __volatile__("yield");
#endif
}

/* Per-VM state of this module (see luna_vm.h). */
struct arm_vm_state {
  pthread_mutex_t g_m;
  struct timespec g_held_since;
  _Atomic unsigned long long g_tag_ns[ARM_LOCK_TAG_MAX];
  _Atomic unsigned long long g_max_hold_ns;
  _Atomic unsigned g_max_hold_tag;
  bool g_parallel;
};
static void arm_vm_init(void *p)
{
  struct arm_vm_state *s = p;
  (void)s;
  { static pthread_mutex_t tmp_g_m = PTHREAD_MUTEX_INITIALIZER; memcpy(&s->g_m, &tmp_g_m, sizeof tmp_g_m); }
}
#ifdef _WIN32
/* PE does not merge weak data symbols; single strong definition, see luna_vm.h. */
struct luna_vm luna_vm = {.activity_lock = PTHREAD_MUTEX_INITIALIZER};
#endif
/* The lookup arm_exec.cpp (C++) uses; see luna_vm.h. */
void *luna_vm_module_ext(int id, size_t size, void (*init)(void *))
{
  return luna_vm_module(id, size, init);
}
static inline struct arm_vm_state *arm_vm(void)
{
  return luna_vm_module(LUNA_VM_ARM, sizeof(struct arm_vm_state), arm_vm_init);
}
#define g_m (arm_vm()->g_m)
#define g_held_since (arm_vm()->g_held_since)
#define g_tag_ns (arm_vm()->g_tag_ns)
#define g_max_hold_ns (arm_vm()->g_max_hold_ns)
#define g_max_hold_tag (arm_vm()->g_max_hold_tag)
#define g_parallel (arm_vm()->g_parallel)
static bool            g_locked;   /* someone owns it */
/* Read without the mutex by arm_lock_yield() on the hot path, so it is an
 * atomic rather than a plain counter: a relaxed load is the same instruction
 * and the race stops being one. */
static _Atomic unsigned g_waiters; /* queued in acquire */
static __thread unsigned t_depth;  /* this thread's recursion depth */

struct arm_lock_waiter {
  pthread_cond_t          cv;
  struct arm_lock_waiter *next;
  _Atomic bool            go;       /* the lock has been handed to me */
  bool                    sleeping; /* parked on cv; read and written under g_m */
};
static struct arm_lock_waiter *g_head, *g_tail;

/* One waiter node per host thread, not one per wait.
 *
 * A thread can only be queued once — arm_lock_acquire() returns immediately
 * when it already holds the lock — so the node is a property of the thread and
 * not of the call.  It used to live on the stack and have its condition
 * variable created and destroyed on every contended acquire, which is a pair
 * of futex-backed allocations on the hottest path the emulator has: with the
 * lock held all the time, every SVC pays it. */
static __thread struct arm_lock_waiter t_waiter;
static __thread bool                   t_waiter_ready;

/* How much of the wall clock somebody holds the lock, and how long the threads
 * that wanted it had to wait.  The two answer different questions, and the
 * summed wait alone is misleading: it counts every waiter, so eight threads
 * queued for one millisecond read as eight.  Held time says whether the SVC
 * layer is what keeps the engines from running in parallel.  Written under
 * g_m; the reporting thread reads them without it, so they are atomics — a
 * relaxed load and store, and a counter that is never torn. */
static _Atomic unsigned long long g_held_ns, g_wait_ns, g_max_wait_ns;

/* Hold time charged to the label the owner set (see arm_lock_tag).  The table
 * is fixed and indexed directly: a label is an SVC number or one of the few
 * reserved ids below it, so there is nothing to allocate and nothing to lock. */
/* The longest single hold, and whose it was.  The summed table says which
 * label costs the most in total; it cannot say which one stopped everything
 * else for forty milliseconds in one go, and that is the number a guest with
 * a periodic thread actually feels. */
static __thread unsigned t_tag;
static __thread unsigned t_tag_saved;

unsigned arm_lock_tag(unsigned tag)
{
  const unsigned prev = t_tag;
  t_tag = tag < ARM_LOCK_TAG_MAX ? tag : 0u;
  return prev;
}

unsigned long long arm_lock_tag_take_ns(unsigned tag)
{
  if (tag >= ARM_LOCK_TAG_MAX) return 0ull;
  return atomic_exchange_explicit(&g_tag_ns[tag], 0ull, memory_order_relaxed);
}

static unsigned long long arm_now_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (unsigned long long)ts.tv_sec * 1000000000ull +
         (unsigned long long)ts.tv_nsec;
}

/* The hold and wait figures above are only ever printed by the slice report
 * (LUNARIA_SLICE_DETAIL), and gathering them costs two clock reads and several
 * atomics per acquire/release pair -- on the path every SVC takes.  Decide once
 * whether anybody will read them. */
static bool arm_stats(void)
{
  static int on = -1;
  if (on < 0) on = getenv("LUNARIA_SLICE_DETAIL") != NULL;
  return on;
}

unsigned long long arm_lock_held_ns(void)
{
  return atomic_load_explicit(&g_held_ns, memory_order_relaxed);
}
unsigned long long arm_lock_wait_ns(void)
{
  return atomic_load_explicit(&g_wait_ns, memory_order_relaxed);
}
unsigned long long arm_lock_max_wait_ns(void)
{
  return atomic_exchange_explicit(&g_max_wait_ns, 0ull, memory_order_relaxed);
}

unsigned long long arm_lock_max_hold_ns(unsigned *tag_out)
{
  if (tag_out)
    *tag_out = atomic_load_explicit(&g_max_hold_tag, memory_order_relaxed);
  return atomic_exchange_explicit(&g_max_hold_ns, 0ull, memory_order_relaxed);
}

/* After fork() the child has only the calling thread.  The lock's owner and every thread queued on it belonged
 * to the parent's other threads, so what they held is never handed back; keep only what the caller itself holds. */
void arm_lock_fork_child(void)
{
  static const pthread_mutex_t fresh = PTHREAD_MUTEX_INITIALIZER;
  memcpy(&g_m, &fresh, sizeof g_m);
  g_head = g_tail = NULL;
  atomic_store_explicit(&g_waiters, 0u, memory_order_relaxed);
  g_locked = t_depth != 0;
  t_waiter_ready = false;
}

void arm_lock_acquire(void)
{
  if (t_depth) {
    ++t_depth;
    return;
  }
  pthread_mutex_lock(&g_m);
  if (!g_locked && !g_head) {
    g_locked = true;
    if (arm_stats()) clock_gettime(CLOCK_MONOTONIC, &g_held_since);
    pthread_mutex_unlock(&g_m);
  } else {
    /* The releaser only touches the node while holding g_m and only reaches
     * for the condition variable of a node marked sleeping, and this thread
     * does not queue again before it has been dequeued, so the node is free
     * again by the time we leave. */
    struct arm_lock_waiter *w = &t_waiter;
    if (!t_waiter_ready) {
      pthread_cond_init(&w->cv, NULL);
      t_waiter_ready = true;
    }
    w->next = NULL;
    atomic_store_explicit(&w->go, false, memory_order_relaxed);
    w->sleeping = false;
    if (g_tail) g_tail->next = w;
    else g_head = w;
    g_tail = w;
    atomic_fetch_add_explicit(&g_waiters, 1u, memory_order_relaxed);
    pthread_mutex_unlock(&g_m);
    const unsigned long long t0 = arm_now_ns();
    if (g_spin_ok < 0)
      g_spin_ok = luna_os_cpu_count() > 2;
    if (g_spin_ok) {
      for (unsigned n = 0;
           !atomic_load_explicit(&w->go, memory_order_acquire); ++n) {
        arm_cpu_relax();
        if ((n & 127u) == 127u && arm_now_ns() - t0 > ARM_LOCK_SPIN_NS)
          break;
      }
    }
    if (!atomic_load_explicit(&w->go, memory_order_acquire)) {
      pthread_mutex_lock(&g_m);
      while (!atomic_load_explicit(&w->go, memory_order_acquire)) {
        w->sleeping = true;
        pthread_cond_wait(&w->cv, &g_m);
      }
      w->sleeping = false;
      pthread_mutex_unlock(&g_m);
    }
    if (arm_stats()) {
      const unsigned long long waited = arm_now_ns() - t0;
      atomic_fetch_add_explicit(&g_wait_ns, waited, memory_order_relaxed);
      unsigned long long worst =
        atomic_load_explicit(&g_max_wait_ns, memory_order_relaxed);
      while (waited > worst &&
             !atomic_compare_exchange_weak_explicit(
               &g_max_wait_ns, &worst, waited,
               memory_order_relaxed, memory_order_relaxed))
        ;
    }
    atomic_fetch_sub_explicit(&g_waiters, 1u, memory_order_relaxed);
    /* g_locked stayed true: the releaser handed ownership straight over. */
  }
  /* The label belongs to this acquisition, not to the thread.  It used to
   * persist, so every acquire that never set one -- a scheduler pass, a guest
   * callback, any internal helper that just takes the lock -- was charged to
   * whichever SVC this thread happened to run last.  That is how one SVC came
   * to "hold" a quarter of the wall clock while the timers inside it summed
   * to a fraction of a second.  Start unlabelled and let the caller name it. */
  t_tag = 0u;
  t_depth = 1;
}

void arm_lock_release(void)
{
  if (!t_depth) return;      /* not ours to release */
  if (--t_depth) return;     /* still held by an outer acquire */
  pthread_mutex_lock(&g_m);
  struct timespec now = g_held_since;
  if (arm_stats()) {
    clock_gettime(CLOCK_MONOTONIC, &now);
    /* tv_nsec borrows across the second boundary on roughly half of all
     * releases (whenever now.tv_nsec < g_held_since.tv_nsec) -- computing
     * that subtraction in unsigned before adding the whole-seconds term
     * wrapped it to just under 2^64 ns instead of going negative, so "mine"
     * came out around 18446744073709.5 ms on those releases. Since that beat
     * every real hold, g_max_hold_ns latched onto the wrapped value instead
     * of the actual longest hold almost as often as not -- the
     * "[slice] longest single hold" line this feeds was reporting garbage,
     * not a rare fluke. Do the subtraction in signed arithmetic, where a
     * borrow is just a negative intermediate, and only convert to unsigned
     * once the true (non-negative, the clock is monotonic) result is known. */
    const long long mine_s =
      (long long)(now.tv_sec - g_held_since.tv_sec) * 1000000000ll +
      ((long long)now.tv_nsec - (long long)g_held_since.tv_nsec);
    const unsigned long long mine = (unsigned long long)mine_s;
    atomic_fetch_add_explicit(&g_held_ns, mine, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_tag_ns[t_tag], mine, memory_order_relaxed);
    {
      unsigned long long prev =
        atomic_load_explicit(&g_max_hold_ns, memory_order_relaxed);
      while (mine > prev &&
             !atomic_compare_exchange_weak_explicit(
               &g_max_hold_ns, &prev, mine,
               memory_order_relaxed, memory_order_relaxed))
        ;
      if (mine >= prev)
        atomic_store_explicit(&g_max_hold_tag, t_tag, memory_order_relaxed);
    }
  }
  struct arm_lock_waiter *w = g_head;
  if (w) {
    g_head = w->next;
    if (!g_head) g_tail = NULL;
    g_held_since = now;          /* handed straight over: still held */
    /* After the store the waiter may run on without g_m, so everything that
     * needs the node is done before it. */
    const bool asleep = w->sleeping;
    atomic_store_explicit(&w->go, true, memory_order_release);
    if (asleep)
      pthread_cond_signal(&w->cv);
  } else {
    g_locked = false;
  }
  pthread_mutex_unlock(&g_m);
}

bool arm_lock_held(void)
{
  return t_depth != 0u;
}

unsigned arm_lock_unlock_all(void)
{
  unsigned d = t_depth;
  if (d) {
    t_tag_saved = t_tag;   /* the same acquisition resumes in relock() */
    t_depth = 1u;
    arm_lock_release();
  }
  return d;
}

void arm_lock_relock(unsigned depth)
{
  if (!depth) return;
  arm_lock_acquire();
  t_tag   = t_tag_saved;
  t_depth = depth;
}

void arm_lock_yield(void)
{
  /* A stale read only gates an optimisation: a stale zero costs one more turn
   * of the caller's loop, a stale non-zero one pointless hand-off.  The
   * hand-off itself needs no waiting — acquire() queues this thread behind
   * the threads already asking. */
  if (!atomic_load_explicit(&g_waiters, memory_order_relaxed))
    return;
  unsigned d = arm_lock_unlock_all();
  if (!d)
    return;
  arm_lock_relock(d);
}

void arm_set_parallel_engines(bool on) {
  g_parallel = on;
}

/* argc/argv/envp/auxv and their strings live in the new stack, not in the
 * old image's heap. Size/width checks precede any writes. */
static void stack_word(unsigned char *at,unsigned width,uint64_t value)
{
  for(unsigned i=0;i<width;++i) at[i]=(unsigned char)(value>>(8*i));
}
static int stack_string_size(const char *text,size_t *total)
{
  if(!text) { errno=EFAULT; return -1; }
  size_t n=strnlen(text,131072);
  if(n==131072 || *total>2097152-n-1) { errno=E2BIG; return -1; }
  *total+=n+1;
  return 0;
}
int guest_stack_build(void *memory,size_t capacity,uint64_t top,
                       const struct guest_stack_spec *s,uint64_t *guest_sp)
{
  if(!memory || !s || !guest_sp || !s->random || !s->filename ||
     (s->word_bytes!=4 && s->word_bytes!=8) ||
     (s->argc && !s->argv) || (s->envc && !s->envp) || (s->auxc && !s->aux) ||
     top<capacity || (s->word_bytes==4 && top>UINT64_C(0x100000000))) {
    errno=EINVAL; return -1;
  }
  if(s->argc>131072 || s->envc>131072 || s->auxc>1024) { errno=E2BIG; return -1; }
  size_t strings=16;
  if(stack_string_size(s->filename,&strings)) return -1;
  for(size_t i=0;i<s->argc;++i) if(stack_string_size(s->argv[i],&strings)) return -1;
  for(size_t i=0;i<s->envc;++i) if(stack_string_size(s->envp[i],&strings)) return -1;
  for(size_t i=0;i<s->auxc;++i) {
    if(!s->aux[i].key || s->aux[i].key==25 || s->aux[i].key==31 ||
       (s->word_bytes==4 && (s->aux[i].key>UINT32_MAX || s->aux[i].value>UINT32_MAX))) {
      errno=EOVERFLOW; return -1;
    }
  }
  size_t words=3+s->argc+s->envc+2*(s->auxc+3);
  size_t table=words*s->word_bytes;
  if(strings>capacity || table>capacity-strings || table+strings>top) { errno=E2BIG; return -1; }
  uint64_t sp=(top-strings-table)&~UINT64_C(15),base=top-capacity;
  if(sp<base) { errno=E2BIG; return -1; }
  unsigned char *bytes=memory,*header=bytes+(size_t)(sp-base);
  size_t cursor=capacity;
  cursor-=16; memcpy(bytes+cursor,s->random,16);
  uint64_t random=base+cursor;
  size_t length=strlen(s->filename)+1;
  cursor-=length; memcpy(bytes+cursor,s->filename,length);
  uint64_t filename=base+cursor;
  stack_word(header,s->word_bytes,s->argc);
  size_t word=1;
  for(size_t i=0;i<s->argc;++i) {
    length=strlen(s->argv[i])+1; cursor-=length;
    memcpy(bytes+cursor,s->argv[i],length);
    stack_word(header+word++*s->word_bytes,s->word_bytes,base+cursor);
  }
  stack_word(header+word++*s->word_bytes,s->word_bytes,0);
  for(size_t i=0;i<s->envc;++i) {
    length=strlen(s->envp[i])+1; cursor-=length;
    memcpy(bytes+cursor,s->envp[i],length);
    stack_word(header+word++*s->word_bytes,s->word_bytes,base+cursor);
  }
  stack_word(header+word++*s->word_bytes,s->word_bytes,0);
  for(size_t i=0;i<s->auxc;++i) {
    stack_word(header+word++*s->word_bytes,s->word_bytes,s->aux[i].key);
    stack_word(header+word++*s->word_bytes,s->word_bytes,s->aux[i].value);
  }
  stack_word(header+word++*s->word_bytes,s->word_bytes,25);
  stack_word(header+word++*s->word_bytes,s->word_bytes,random);
  stack_word(header+word++*s->word_bytes,s->word_bytes,31);
  stack_word(header+word++*s->word_bytes,s->word_bytes,filename);
  stack_word(header+word++*s->word_bytes,s->word_bytes,0);
  stack_word(header+word++*s->word_bytes,s->word_bytes,0);
  *guest_sp=sp;
  return 0;
}

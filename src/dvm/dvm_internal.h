/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Shared between the interpreter (dvm.c) and the built-in class library
 * (dvm_runtime.c).  Not part of the module's public interface.
 */

#pragma once

#include "dvm/dvm.h"
#include "lunaria_file.h"

#include <stdatomic.h>
#include <string.h>

/* FNV-1a over a NUL-terminated string.  Written as a plain loop so that, for a
 * string literal, the compiler folds the whole call to a constant at -O2. */
static inline __attribute__((always_inline)) uint32_t dvm_fnv1a(const char *s)
{
  uint32_t h = 2166136261u;
  for (; *s; ++s) h = (h ^ (unsigned char)*s) * 16777619u;
  return h;
}

/* Equality of two NUL-terminated strings for lookup tables, where nearly every
 * comparison is a mismatch.  Identical pointers and a different first byte
 * decide most cases without the call into libc; only a plausible match pays
 * for strcmp(). */
static inline bool dvm_streq(const char *a, const char *b)
{
  return a == b || (*a == *b && !strcmp(a, b));
}

/* A built-in method: implemented in C, but visible to bytecode exactly like a
 * dex method.  `args` excludes `this` (passed separately). */
typedef bool (*dvm_builtin_fn)(struct dvm *vm, dvm_ref self,
                               const union dvm_value *args, int nargs,
                               union dvm_value *out);

/* Live invocation chain, including C builtins and native bridges. Nodes
 * belong to the invoking thread's C stack; the GIL switches only its head. */
struct dvm_local_root {
  dvm_ref ref;
  struct dvm_local_root *next;
};
struct dvm_call_frame {
  struct dvm_method *method;
  struct dvm_call_frame *previous;
  /* All live invocations, including parked Java threads, remain registered
   * under the GIL. Registers are conservative 32-bit Dalvik root slots. */
  struct dvm_call_frame *live_next, *live_previous;
  dvm_ref self;
  const uint32_t *arguments, *registers;
  uint32_t argument_count, register_count;
  const uint64_t *result;
  uint64_t serial;
  struct dvm_local_root *locals;
};

struct dvm_field {
  const char *name;   /* into the dex mapping, or a literal for builtins */
  const char *type;   /* descriptor */
  uint32_t access;
  struct dvm_class *cls;
  uint16_t slot;      /* index into instance or static slot array */
  uint8_t width;      /* 1 or 2 slots */
  char kind;          /* Z B C S I J F D L, or '[' folded into 'L' */
};

#define DVM_FIELD_MISSING 0xffffu /* slot of a cached negative lookup */

/* Grouped by size so there is no interior padding (120 bytes); a
 * class's whole method table is allocated up front, so this is paid for every
 * method of every loaded class. */
struct dvm_method {
  /* 8-byte */
  struct dvm_class *cls;
  const char *name;
  char *sig;          /* borrowed from dex proto_cache, owned if dex is NULL */
  const char *shorty; /* into the dex mapping, or NULL for builtins */
  struct dex_file *dex;
  dvm_builtin_fn builtin;
  struct dvm_dex *dd_cache; /* the dex that owns `dex`, found once */
  struct dex_code code;
  /* 4-byte */
  uint32_t access;
  uint32_t dex_method_index, dex_code_offset;
  uint32_t name_hash;   /* dvm_fnv1a(name) | 1, filled on first use; 0 = not yet */
  /* 16 bits are enough (a dex method has at most 65535 registers) and keep the
   * struct free of padding. */
  uint16_t arg_slots; /* parameter registers, excluding `this` */
  uint16_t arg_count; /* declared parameters */
  /* 1-byte */
  bool has_code;
  bool placeholder_warned; /* a no-op scaffold has reported itself once */
  char ret_kind;
  uint8_t call_flags;  /* classify_call() in dvm.c; 0 until the first call */
};
_Static_assert(sizeof(struct dvm_method) <= 120 || sizeof(void *) != 8,
               "struct dvm_method grew: keep fields grouped by size");

/* Whether run() has something to execute: bytecode, a host builtin, or a JNI
 * native.  fbjni's NativeRunnable.run() is declared native and bound by
 * RegisterNatives, so it has neither code nor builtin yet it is the work a
 * React Native message queue thread exists to run. */
static inline bool dvm_method_runnable(const struct dvm_method *m)
{
  return m && (m->has_code || m->builtin || (m->access & DEX_ACC_NATIVE));
}

/* One resolved lookup, cached on the class it was asked of.  `hash` is zero
 * in an unused slot, so the table needs no separate occupancy word. */
struct dvm_mcache_slot {
  uint32_t hash;
  bool any_sig;             /* asked for without a signature */
  struct dvm_method *m;     /* its own name and signature are the key */
};

/* Grouped by size (8-byte, 4-byte, then 1-byte fields) so there is no
 * interior padding: 224 -> 192 bytes per class.  Keep new fields in their size
 * group; the assertion below catches a layout that reintroduces padding. */
struct dvm_class {
  /* 8-byte */
  char *desc;         /* "Lcom/foo/Bar;" */
  char *name;         /* "com/foo/Bar" */
  struct dvm_class *super;
  struct dvm_class **ifaces;
  struct dex_file *dex;
  /* Generic metadata for builtins comes from the Android boot class path,
   * which is not a dex in this VM.  DEX classes read their Signature
   * annotation instead. */
  const char *runtime_signature;
  struct dvm_field *ifields;
  struct dvm_field *sfields;
  union dvm_value *sslots;    /* one per static field, wide fits in one */
  struct dvm_method *methods;
  uint64_t init_owner;        /* logical Java Thread while initialising */
  struct dvm_class *elem;     /* arrays */
  struct dvm_class *hash_next;
  /* Methods already looked up on this class — see dvm_find_method(). */
  struct dvm_mcache_slot *mcache;

  /* 4-byte */
  int nifaces;
  uint32_t access;
  uint32_t class_def_idx;
  uint32_t static_values_off;
  dvm_ref type_parameters; /* cached TypeVariable[] for stable identity */
  dvm_ref enum_constants;    /* shared result of values() */
  int nifields;
  int nsfields;
  int nsslots;
  int nmethods;
  int islots;                 /* instance slots including the superclass */
  int init_state;             /* 0 unloaded, 1 running <clinit>, 2 done, 3 erroneous */
  int unresolved_dexes;       /* DEX count at the last unsuccessful lookup */
  dvm_ref class_object;       /* the java.lang.Class instance, made lazily */
  dvm_ref defining_loader;    /* generated classes retain their loader */
  uint32_t desc_hash;         /* dvm_str_hash(desc): rejects chain entries without a strcmp */
  uint32_t mcache_cap;        /* a power of two, or 0 before the first put */
  uint32_t mcache_len;

  /* 1-byte */
  bool is_array;
  bool is_primitive;
  bool is_interface;
  bool external;              /* no dex definition: host stubs own it */
  /* Invented by dvm__class_by_desc()'s last resort: no dex defines it and the
   * emulator does not implement it either.  For the platform's namespaces
   * that is a stub standing in for something a device really has; for the
   * application's own namespace it is a class that does not exist, and
   * bytecode that names it must be told so.  See new-instance in dvm.c. */
  bool synthesized;
  char elem_kind;             /* arrays */
  bool generated_proxy;
};
_Static_assert(sizeof(struct dvm_class) <= 192 || sizeof(void *) != 8,
               "struct dvm_class grew: keep fields grouped by size");

enum dvm_obj_kind {
  DVM_OBJ_PLAIN,
  DVM_OBJ_STRING,
  DVM_OBJ_ARRAY,
  DVM_OBJ_CLASS,      /* a java.lang.Class */
  DVM_OBJ_EXTERNAL,   /* wraps a host jobject */
};

/* Fields are ordered by size (8-byte, then 4-byte, then 1-byte) so the struct
 * carries no interior padding: 168 bytes became 144 per object, and every
 * object in a 4096-slot heap block pays it.  Keep new fields in their size
 * group; the assertion below catches a layout that reintroduces padding. */
/* What only a few objects ever need; allocated on first use. */
struct dvm_object_extra {
  /* Java object monitor.  VM state is inspected while GIL is held; waits
   * release GIL through dvm_gil_wait_for(), so no host mutex is needed per
   * object.  The owner is a small process-local thread token, not pthread_t,
   * keeping this representation plain C and comparable. */
  uint64_t monitor_owner;
  uint64_t monitor_seq;
  uint32_t monitor_depth;
  /* A materialised DEX annotation.  Its object class is the annotation
   * interface, while annotation_dex and annotation_off identify the encoded
   * element values.  Keeping the immutable mapping reference on the object
   * avoids a global side table and needs no lock beyond the VM GIL. */
  uint32_t annotation_off;
  struct dex_file *annotation_dex;
  /* Optional owner passed to data_destroy when data is an interior pointer
   * (for example an unaligned window into a file mapping). */
  void *data_owner;
  uint16_t *string_units; /* lazy immutable String index; NULL for ASCII */
};

struct dvm_object {
  /* 8-byte */
  struct dvm_class *cls;
  char *utf8;             /* strings */
  void *data;             /* arrays */
  /* Builtin payloads may own nested allocations. The callback releases
   * those allocations and the payload itself; plain arrays use free(). */
  void (*data_destroy)(void *);
  /* java.lang.Class */
  struct dvm_class *klass;
  /* instance fields */
  union dvm_value *slots;
  struct dvm_object_extra *extra; /* read through dvm__extra() */

  /* 4-byte */
  union {
    uint32_t pins;       /* live slots */
    dvm_ref next_free;   /* dead slots only */
  };
  uint32_t builtin_frame; /* native temporaries live until their builtin returns */
  uint32_t host_handle;   /* jobject, for DVM_OBJ_EXTERNAL and lazily bound */
  uint32_t utf8_len;
  uint32_t builder_capacity; /* bytes including NUL; mutable builders only */
  uint32_t string_length;
  int32_t string_hash;
  uint32_t length;           /* arrays */

  /* 1-byte */
  uint8_t kind;            /* enum dvm_obj_kind */
  bool managed_retained;   /* managed edges protect temporary storage, not GC roots */
  bool host_binding_owned; /* one bridge global/pin, not a managed root */
  bool string_index_ready;
  bool string_hash_ready;  /* string_hash is valid; an immutable String only */
  char elem_kind;
  uint8_t live;            /* enum dvm_live */
  bool unrooted;           /* touched after a collection had found it unreachable: a root from then on */
};
/* A collection condemns what it cannot reach and the next one frees it. Until
 * then dvm__obj() brings back an object that somebody still names. */
enum dvm_live { DVM_FREE, DVM_LIVE, DVM_CONDEMNED };
_Static_assert(sizeof(struct dvm_object) <= 96 || sizeof(void *) != 8,
               "struct dvm_object grew: keep fields grouped by size");

/* A call in 32 bits, never zero.  Two live calls with one tag only keep a
 * temporary a little longer. */
static inline uint32_t dvm__frame_tag(uint64_t serial) { return (uint32_t)serial | 1u << 31; }

/* Reading: an object without the extra part has all of it zero. */
static inline const struct dvm_object_extra *dvm__extra(const struct dvm_object *o)
{
  static const struct dvm_object_extra none;
  return o->extra ? o->extra : &none;
}
/* Writing: NULL only when out of memory. */
static inline struct dvm_object_extra *dvm__need_extra(struct dvm_object *o)
{
  if (!o->extra) o->extra = calloc(1, sizeof *o->extra);
  return o->extra;
}

static inline bool dvm__annotate(struct dvm_object *o, struct dex_file *dex, uint32_t off)
{
  struct dvm_object_extra *extra = dvm__need_extra(o);
  if (!extra) return false;
  extra->annotation_dex = dex;
  extra->annotation_off = off;
  return true;
}

/* Objects per heap block.  Big enough that growth is rare, small enough that
 * a VM which allocates a handful of objects does not reserve a megabyte. */
#define DVM_HEAP_BLOCK 4096u

#define DVM_MAX_FRAMES 256
#define DVM_CLASS_HASH 1024

struct dvm_dex {
  struct dex_file file;
  struct luna_view view;   /* the bytes file points into */
  dvm_ref defining_loader; /* null for the application class path */
  bool unattached;         /* opened through DexFile; no loader has defined from it yet */
  dvm_ref java_dex_file;   /* pinned DexFile backing the published path element */
  /* Per-index resolution caches.  A dex index is only meaningful inside its
   * own file, so the caches live here rather than in the VM. */
  struct dvm_class **type_cache;
  struct dvm_method **method_cache;
  char **proto_cache;
  /* A field that resolved to nothing (host-backed classes carry no state
   * here) has an allocated entry of its own, marked DVM_FIELD_MISSING. */
  struct dvm_field **field_cache;
  dvm_ref *string_cache;
};
dvm_ref dvm__dex_defining_loader(struct dvm *vm, const struct dvm_dex *dex);

struct dvm_attached_thread {
  uint64_t token;
  dvm_ref thread;
};
struct dvm_network_callback {
  dvm_ref callback, network;
  bool online;
};
struct dvm_app_op {
  struct dvm_app_op *next;
  int32_t uid;
  unsigned active;
  char *op;
  char package[];
};

/* Empty a static lookup cache that belongs to an older VM.  The interpreter lock
 * covers these caches, so every Java thread shares one and none needs its own.
 * The first VM finds them zero; clearing would only fault their pages in. */
#define DVM_CACHE_SYNC(vm, cache, generation) do {          \
    if ((generation) != (vm)->field_cache_generation) {         \
      if (generation) memset(&(cache), 0, sizeof (cache));      \
      (generation) = (vm)->field_cache_generation;              \
    }                                                           \
  } while (0)

struct dvm {
  struct dvm_app_op *app_ops;
  struct luna_raster_jobs *raster_jobs;
  bool raster_jobs_initialized;
  dvm_ref application_class_loader, bootstrap_class_loader;
  dvm_ref legacy_http_class_loader;
  bool http_redirects_disabled; /* VM default under the GIL, initially follow. */
  uint64_t field_cache_generation;
  uint64_t class_epoch; /* moves whenever a class or a dex arrives: remembered misses end */
  /* Android's default-network InetAddress cache, MRU last, under the GIL.
   * Both references are pinned; the result is InetAddress[] or an error String. */
  struct {
    dvm_ref host,result;
    uint64_t expires;
  } inet_address_cache[16];
  unsigned inet_address_cache_count;
  /* ui_is_a(): view class names already resolved to their classes, keyed by
   * the caller's string literal.  Per VM because classes belong to one. */
  struct {
    const char *key;
    struct dvm_class *cls;
    int missing_at;
  } is_a_cache[1024];
  _Atomic unsigned device_keyguard_state;
  _Atomic bool stopping;
  _Atomic int process_exit_phase; /* 0 live, 1 publishing, 2 terminal */
  _Atomic int process_exit_status;
  dvm_ref runtime_instance, shutdown_hooks_lock;
  bool runtime_shutting_down; /* hooks and registration are under the GIL */
  dvm_ref *shutdown_hooks;
  size_t shutdown_hook_count, shutdown_hook_capacity;
  int io_cancel[2]; /* readable until destruction once process stop is requested */
  struct bytecode_thread *host_threads; /* joinable Java threads, under GIL */
  struct dvm_hooks hooks;
  int (*service_submit)(void *,const char *,const void *,size_t);
  void *service_submit_user; /* configured before Application startup, under GIL */
  dvm_ref pending_intents; /* live IntentSender tokens, under GIL */
  uint64_t executor_sequence; /* FIFO order of equal-deadline tasks, under GIL */
  struct dvm_alarm *alarms; /* process-local AlarmManager service, under GIL */
  struct rt_codec *active_codecs; /* asynchronous MediaCodec, under GIL */
  struct rt_surface_texture *surface_textures; /* frame listeners, under GIL */
  dvm_ref content_providers; /* attached local providers, under GIL */
  bool providers_starting; /* external acquisition waits for batch publication */
  dvm_ref active_network, network_caps, network_info;
  struct dvm_network_callback *network_callbacks;
  size_t nnetwork_callbacks;
  dvm_ref *layout_observers;
  size_t nlayout_observers,layout_observer_capacity;
  bool insets_pass_pending;
  bool sysui_pass_pending;
  bool network_dispatching;

  /* Each dex is its own allocation.  Methods and classes keep a
   * `struct dex_file *` into it, and dex_of() resolves that pointer back to
   * its dvm_dex, so the storage must never move — an array grown with
   * realloc() left those pointers dangling, and constant-pool indices then
   * resolved against whatever dex happened to land at the old address. */
  struct dvm_dex **dexes;
  int ndexes, dexes_cap;

  struct dvm_class *class_hash[DVM_CLASS_HASH];
  struct dvm_class **classes;    /* every class, for teardown */
  int nclasses, classes_cap;

  /* Objects, in blocks that never move — see heap_slot() in dvm.c. */
  struct dvm_object **heap_blocks;
  uint32_t heap_nblocks;
  uint32_t heap_size, heap_cap;
  uint32_t free_head, free_tail;
  uint64_t heap_allocated; /* bytes since the last collection, and how many start the next */
  uint64_t heap_limit, heap_step;
  struct dvm_call_frame *live_frames;
  uint64_t next_frame_serial;

  dvm_ref exception;
  dvm_ref content_observers; /* process ContentResolver registrations */
  /* Frames the current exception unwound through, innermost first.  A bare
   * "NullPointerException: String.length" says nothing about which of the
   * app's methods hit it; this makes an uncaught throw locatable without
   * turning on the full call trace. */
  struct dvm_method *exc_trace[16];
  int nexc_trace;
  dvm_ref exc_ref;      /* the object the trace belongs to */

  /* Handler / Looper posts, and Thread.start fallback when a host thread
   * cannot be created (LUNARIA_DVM_THREADS=0 or pthread_create failure).
   * Executor workers go through Thread.start → host threads; they must not
   * live here.  Android's MessageQueue has no fixed 256-message limit;
   * legitimate delayed posts can exceed that during a long download. */
  dvm_ref *pending_threads;
  /* Whether each entry came from Thread.start() rather than Handler.post():
   * a posted Runnable runs on the main thread, and app code asserts on that. */
  bool *pending_is_thread;
  /* Monotonic millisecond stamp before which the entry must not run.  A
   * postDelayed() whose delay is dropped turns every "do this unless the fast
   * path beats me to it" timeout into an unconditional one. */
  uint64_t *pending_due_ms;
  /* Handler.post target Looper.  0 = main drain (also Thread.start).  A
   * background Looper.loop() only takes entries tagged with its own ref —
   * otherwise SwappyDisplayManager$LooperThread greedily runs every posted
   * Runnable on the wrong thread and holds the interpreter lock for them. */
  dvm_ref *pending_looper;
  /* The Handler an entry was posted through, and the token it carried.
   * Handler.removeCallbacksAndMessages(token) is defined in terms of both —
   * "this handler's pending posts and messages, keeping only those whose
   * token differs" — so with neither recorded the call had nothing to key on
   * and did nothing.  A Thread.start() entry has no handler and no token. */
  dvm_ref *pending_owner;
  dvm_ref *pending_token;
  dvm_ref velocity_pool[2];
  unsigned velocity_pool_count;
  struct dvm_nsd *nsd;
  dvm_ref *active_object_animators;
  size_t nactive_object_animators, active_object_animators_cap;
  int npending, pending_cap;
  dvm_ref message_pool[50];
  unsigned message_pool_size;
  dvm_ref resource_bundle_cache; /* per-VM default classpath bundle cache */
  /* The Thread the interpreter is currently inside, or 0 for the main one. */
  dvm_ref cur_thread;
  dvm_ref default_trust_manager, keystore_entries;
  bool keystore_hydrated;
  dvm_ref accepted_issuers; /* host CA snapshot belongs to this VM */
  dvm_ref main_thread;
  dvm_ref main_looper; /* Process-owned Looper; never a reference into another VM. */
  uint64_t main_display_pulse;
  unsigned main_transaction_depth; /* lifecycle work holds the main Looper until completion */
  uint64_t main_host_thread;
  dvm_ref main_thread_group, system_thread_group;
  struct dvm_attached_thread native_threads[256];
  /* How many drains of the pending queue are on the stack.  This used to be a
   * flat re-entrancy lock, which made every blocking wait inside a Runnable
   * unsatisfiable: the work being waited for sits in this same queue, so a
   * drain that refuses to nest can never deliver it.  Volley's
   * NetworkDispatcher could not run while a Netmarble SDK call sat in
   * CountDownLatch.await() for its response, so the wait burned its whole
   * 15 s timeout with the VM frozen and the request "failed".  The entry
   * being executed is taken off the pending list before it runs, so a nested
   * drain cannot re-enter it — only the depth needs a bound. */
  int drain_depth;
  bool quiet_uncaught;  /* a parked worker is not an error to report */
  /* Set when the current thread has parked rather than failed: the unwind
   * runs to the top of the thread instead of stopping at a catch clause.
   * See dvm__park() in dvm_runtime.c. */
  bool parked;
  uint32_t exc_pc;      /* bytecode offset of the throw, innermost frame */
  /* The frame currently interpreting bytecode.  Reconstructing the innermost
   * frame from the unwind mis-attributes a throw whenever an inner frame
   * catches and rethrows, so the throw stamps itself here instead. */
  /* Atomic because the sampling profiler in dvm.c reads it from its own
   * thread while the interpreter writes it; the write is a relaxed store of
   * a pointer, which is what it already was. */
  struct dvm_method *_Atomic cur_method;
  uint32_t cur_pc;
  /* The bytecode methods currently on the interpreter's stack, outermost
   * first.  Frames live on the C stack, so without this there is nothing to
   * build Thread.getStackTrace() from — and SDKs log their own API calls by
   * reading the caller's name out of that trace. */
  struct dvm_method *callstack[128];
  int ncallstack;
  struct dvm_call_frame *invoke_frame;
  int depth;
  int trace;
  /* Captured before runtime installation and any application code. */
  int64_t process_start_elapsed_ms;
  int64_t process_start_uptime_ms;
  int32_t date_parse_century_start;
  /* Instructions until the interpreter looks at its locks and limits again, and
   * how many will have run by then since dvm_create: see refuel() in dvm.c. */
  int32_t fuel;
  uint64_t steps;
  uint64_t call_steps;  /* since the outermost dvm_call, for the step limit */
  uint64_t step_limit;

  /* Interned string literals, keyed by contents. */
  struct dvm_intern *interns;
  int ninterns, interns_cap;

  /* Names of classes we have already reported as missing, so a hot call site
   * does not fill the log. */
  char **missing;
  int nmissing, missing_cap;
};

/* The interpreter state that belongs to a thread rather than to the VM.
 *
 * The fields stay on `struct dvm` where the interpreter and the thousands of
 * built-in methods already read them by name; only one thread interprets at a
 * time, so the lock hands them over by saving the outgoing thread's copy and
 * loading the incoming one's.  That is what keeps this change out of the
 * built-in class library entirely — see dvm_gil_acquire() in dvm.h. */
struct dvm_tstate {
  dvm_ref exception;
  struct dvm_method *exc_trace[16];
  int nexc_trace;
  dvm_ref exc_ref;
  uint32_t exc_pc;
  dvm_ref cur_thread;
  int drain_depth;
  bool quiet_uncaught;
  bool parked;
  struct dvm_method *cur_method;
  uint32_t cur_pc;
  struct dvm_method *callstack[128];
  int ncallstack;
  struct dvm_call_frame *invoke_frame;
  int depth;
  uint64_t call_steps;
  uint64_t step_limit;
};
void dvm__tstate_save(struct dvm *vm, struct dvm_tstate *t);
void dvm__tstate_load(struct dvm *vm, const struct dvm_tstate *t);
/* A thread that has not interpreted yet starts from the VM's defaults rather
 * than from whatever the previous holder of the lock left behind. */
void dvm__tstate_reset(struct dvm *vm);
/* Marks the calling host thread as one started for bytecode. */
void dvm__mark_bytecode_thread(void);

bool dvm__runtime_hook(struct dvm *, dvm_ref, const union dvm_value *, int, union dvm_value *);
bool dvm__runtime_exit(struct dvm *, dvm_ref, const union dvm_value *, int, union dvm_value *);

/* dvm.c */
struct dvm_class *dvm__register_builtin(struct dvm *vm, const char *desc);
struct dvm_class *dvm__define_primitive(struct dvm *vm, const char *desc);
struct dvm_class *dvm__class_by_desc(struct dvm *vm, const char *desc);
void dvm__activity_attach(struct dvm *vm, dvm_ref activity);
void dvm__activity_visible(struct dvm *vm, dvm_ref activity);
/* Activity.dispatchActivity{Pre,Post}<step>(): see dvm_runtime.c. */
void dvm__activity_dispatch(struct dvm *vm, dvm_ref activity, const char *step,
                            bool post, dvm_ref bundle);
void dvm__main_queue_idle(struct dvm *vm, bool dispatched);

int dvm__field_slot(struct dvm *vm, struct dvm_class *cls, const char *name, const char *type);
bool dvm__class_assignable(struct dvm *vm, struct dvm_class *from,
                           struct dvm_class *to);
struct dvm_object *dvm__obj(struct dvm *vm, dvm_ref ref);
void dvm__throwable_capture(struct dvm *vm, dvm_ref throwable);
/* A non-escaping builtin may discard its newly imported JNI copies. */
bool dvm__builtin_borrows_jni_payloads(const struct dvm_method *method);
void dvm__discard_temporary(struct dvm *vm,dvm_ref ref);
/* Consume a malloc buffer with room for a terminator, even on failure. */
dvm_ref dvm__take_string(struct dvm *vm, char *bytes, size_t len);
/* Drop the JNI bridge's wrapper for a native-made object once native code has let go of it. */
bool dvm_jni_release_idle_wrapper(struct dvm *vm, dvm_ref ref, uint32_t host);
void dvm__throw(struct dvm *vm, const char *class_name, const char *fmt, ...);
void dvm__warn_placeholder(struct dvm *vm);
/* The builtin whose body is running, for the handful of handlers bound to
 * several overloads at once (Field.get/getInt/..., Field.set/setInt/...)
 * whose behaviour differs by which one the caller named. */
static inline struct dvm_method *dvm__builtin_method(const struct dvm *vm)
{
  const struct dvm_call_frame *f = vm ? vm->invoke_frame : NULL;
  while (f && !(f->method && f->method->builtin)) f = f->previous;
  return f ? f->method : NULL;
}

/* Field resolution starts at the class named by the accessing code, rather
 * than at the receiver's runtime class. The caller supplies an owner from the
 * receiver's superclass chain, as a resolved dex field reference does.
 * NULL retains the public API's lookup from the receiver's runtime class. */
bool dvm__get_field_from(struct dvm *vm, dvm_ref obj, struct dvm_class *owner,
                         const char *name, const char *type,
                         union dvm_value *out);
bool dvm__set_field_from(struct dvm *vm, dvm_ref obj, struct dvm_class *owner,
                         const char *name, const char *type,
                         union dvm_value val);

/* Call-site caches for the host's by-name accessors.
 *
 * The host reads Java fields and finds methods by name thousands of times a
 * frame (ui_int(view, "paddingLeft"), String.equals reading "value").  Each
 * call hashed the name and compared it with strcmp.  When the name and type are
 * string literals their addresses never change, so the call site can remember
 * the answer for the receiver class it last saw and skip all of that: a field
 * read becomes one tagged-word compare and an array load.  A word packs the
 * class (address >> 4, 44 bits), the field slot (12 bits) and a VM generation
 * (8 bits, so an address reused by a later VM never matches), and is read and
 * written whole, so no lock is needed.  Non-literal names take the ordinary
 * path. */
/* Eight receiver classes per call site: a loop that walks every kind of view
 * reads the same field from all of them. */
struct dvm_field_ic {
  _Atomic uint64_t w[8];
  _Atomic unsigned next;
};
bool dvm__get_field_ic(struct dvm *vm, dvm_ref obj, struct dvm_class *owner,
                       const char *name, const char *type, union dvm_value *out,
                       struct dvm_field_ic *ic);
bool dvm__set_field_ic(struct dvm *vm, dvm_ref obj, struct dvm_class *owner,
                       const char *name, const char *type, union dvm_value val,
                       struct dvm_field_ic *ic);
struct dvm_class *dvm__find_class_ic(struct dvm *vm, const char *name,
                                     _Atomic uint64_t *ic);
struct dvm_class *dvm__class_by_desc_ic(struct dvm *vm, const char *desc,
                                        _Atomic uint64_t *ic);
struct dvm_method_ic {
  uint64_t generation;
  struct dvm_class *cls;
  struct dvm_method *m;
};
struct dvm_method *dvm__find_method_ic(struct dvm *vm, struct dvm_class *cls,
                                       const char *name, const char *sig,
                                       struct dvm_method_ic *ic);
#if defined(__GNUC__) && !defined(__cplusplus) && !defined(DVM_NO_CALLSITE_CACHE)
#define DVM_LITERAL2(a, b) (__builtin_constant_p(a) && __builtin_constant_p(b))
#define dvm_get_field(vm, obj, name, type, out) \
   ({ DVM_LITERAL2(name, type) \
    ? ({ static struct dvm_field_ic ic_; dvm__get_field_ic((vm), (obj), NULL, (name), (type), (out), &ic_); }) \
    : (dvm_get_field)((vm), (obj), (name), (type), (out)); })
#define dvm_set_field(vm, obj, name, type, val) \
   ({ DVM_LITERAL2(name, type) \
    ? ({ static struct dvm_field_ic ic_; dvm__set_field_ic((vm), (obj), NULL, (name), (type), (val), &ic_); }) \
    : (dvm_set_field)((vm), (obj), (name), (type), (val)); })
#define dvm__get_field_from(vm, obj, owner, name, type, out) \
   ({ DVM_LITERAL2(name, type) \
    ? ({ static struct dvm_field_ic ic_; dvm__get_field_ic((vm), (obj), (owner), (name), (type), (out), &ic_); }) \
    : (dvm__get_field_from)((vm), (obj), (owner), (name), (type), (out)); })
#define dvm__set_field_from(vm, obj, owner, name, type, val) \
   ({ DVM_LITERAL2(name, type) \
    ? ({ static struct dvm_field_ic ic_; dvm__set_field_ic((vm), (obj), (owner), (name), (type), (val), &ic_); }) \
    : (dvm__set_field_from)((vm), (obj), (owner), (name), (type), (val)); })
#define dvm_find_class(vm, name) \
   ({ __builtin_constant_p(name) \
    ? ({ static _Atomic uint64_t ic_; dvm__find_class_ic((vm), (name), &ic_); }) \
    : (dvm_find_class)((vm), (name)); })
#define dvm__class_by_desc(vm, desc) \
   ({ __builtin_constant_p(desc) \
    ? ({ static _Atomic uint64_t ic_; dvm__class_by_desc_ic((vm), (desc), &ic_); }) \
    : (dvm__class_by_desc)((vm), (desc)); })
#define dvm_find_method(vm, cls, name, sig) \
   ({ DVM_LITERAL2(name, sig) \
    ? ({ static _Thread_local struct dvm_method_ic ic_; dvm__find_method_ic((vm), (cls), (name), (sig), &ic_); }) \
    : (dvm_find_method)((vm), (cls), (name), (sig)); })
#endif

bool dvm__monitor_enter(struct dvm *vm, dvm_ref ref);
bool dvm__monitor_try_enter(struct dvm *vm, dvm_ref ref);
bool dvm__monitor_exit(struct dvm *vm, dvm_ref ref);
bool dvm__binder_pump_idle(void);
bool dvm__monitor_wait(struct dvm *vm, dvm_ref ref, uint64_t timeout_ms,
                       bool *notified);
/* Thread interruption.  take_interrupt answers and clears the current
 * thread's interrupt status; set_wait records the channel it is about to block
 * on (0 when it stops), which is what Thread.interrupt() signals. */
dvm_ref dvm__current_thread(struct dvm *vm);
bool dvm__logical_main_thread(struct dvm *vm);
bool dvm__thread_take_interrupt(struct dvm *vm);
void dvm__thread_set_wait(struct dvm *vm, uintptr_t channel);
/* java.lang.Thread.State declaration order. Updated only with the GIL held. */
enum dvm_thread_state {
  DVM_THREAD_NEW, DVM_THREAD_RUNNABLE, DVM_THREAD_BLOCKED,
  DVM_THREAD_WAITING, DVM_THREAD_TIMED_WAITING, DVM_THREAD_TERMINATED
};
void dvm__thread_set_state(struct dvm *vm, dvm_ref thread,
                           enum dvm_thread_state state);

bool dvm__monitor_notify(struct dvm *vm, dvm_ref ref, bool all);
bool dvm__monitor_held(struct dvm *vm, dvm_ref ref);
bool dvm__monitor_state(struct dvm *vm, dvm_ref ref, bool current,
                        uint32_t *depth);
dvm_ref dvm__intern(struct dvm *vm, const char *utf8);
char dvm__kind_of(const char *desc);
int dvm__slots_of(char kind);
bool dvm__sig_param(const char *sig, int idx, char *buf, size_t sz);

/* Dispatch to the host stub layer for a class with no dex definition. */
bool dvm__call_out(struct dvm *vm, struct dvm_class *cls, const char *name,
                   const char *sig, bool is_static, bool is_native,
                   dvm_ref self, const uint32_t *slots, int nslots,
                   union dvm_value *out);

/* java.lang.reflect.Proxy: if `self` is a Proxy/$ProxyN instance, forward the
 * call through its InvocationHandler and return true.  Otherwise false. */
bool dvm_proxy_try_invoke(struct dvm *vm, dvm_ref self, struct dvm_class *cls,
                          const char *name, const char *sig,
                          const union dvm_value *args, int nargs,
                          union dvm_value *out);

/* Steps a bytecode-started thread may run before it is considered parked. */
#define DVM_THREAD_SLICE (2u * 1000u * 1000u)

/* Bytes moved is progress, so it resets the slice.
 *
 * The step limit is there to catch code that loops without getting anywhere.
 * A loop that is reading a socket and writing a file is getting somewhere, and
 * the amount of bytecode it runs is set by the size of what it is moving —
 * the game's content download is 13.7 GB, which is orders of magnitude past
 * any fixed step budget.  Aborting that call throws java.lang.Error into
 * AsyncTask.doInBackground() and the app reports a failed download; on a
 * device the task simply runs until it is done.  So an I/O builtin that
 * actually transferred bytes clears the counter, and a spin that transfers
 * nothing still trips it. */
/* How often the interpreter offers the lock to a waiting thread, in bytecode
 * instructions.  Must be a power of two — the check is on the hot path and is
 * written as a mask.  At a few hundred million instructions a second this is a
 * hand-off opportunity roughly every hundred microseconds, which is far below
 * a frame and far above the cost of the hand-off itself. */
#define DVM_GIL_YIELD_STEPS 32768u

/* The same for the ARM execution lock, which a JNI call from guest code is
 * still holding while it runs Java (see the yield in the dispatch loop).  It
 * is shorter because the cost of the offer is a single relaxed load when
 * nobody is waiting, and because what is waiting on the other side is the
 * frame pump: a whole frame's worth of bytecode with the lock held is a frame
 * nobody presents and a Looper callback nobody runs. */
#define DVM_AEL_YIELD_STEPS 4096u

/* Longest a blocking primitive waits for something only another thread can
 * produce.  A thread with its own stack may legitimately wait forever, but a
 * wait on something that will never arrive would keep that thread and
 * everything it references alive for the rest of the run, so the wait ends and
 * says so rather than becoming a leak nobody can see. */
#define DVM_BLOCK_MAX_MS 30000u

/* Whether any bytecode thread other than the pending queue could still produce
 * a result.  The blocking primitives used to answer this with "is the pending
 * queue empty", which stopped being the same question once bytecode ran on
 * host threads. */
bool dvm__other_threads_live(void);

/* Bytes one element of a `kind` array occupies, which is how dvm_new_array()
 * lays the payload out.  It is also the scale sun.misc.Unsafe reports for that
 * array class, so an offset a caller computed from arrayIndexScale() divides
 * back to the element index. */
static inline int dvm__elem_width(char kind)
{
  switch (kind) {
  case 'Z':
  case 'B':
    return 1;
  case 'C':
  case 'S':
    return 2;
  case 'J':
  case 'D':
    return 8;
  default:
    return 4;
  }
}

#define DVM_IO_PROGRESS_BYTES 4096u
static inline void dvm__note_io_progress(struct dvm *vm, size_t bytes) {
  /* Only a bulk transfer counts.  Incidental I/O — a preference file, a log
   * line, a small config read — happens on every other call, and clearing the
   * budget for those would disable the limit everywhere and let one Runnable
   * hold the VM for as long as it likes. */
  if (vm && bytes >= DVM_IO_PROGRESS_BYTES) vm->call_steps = 0;
}

/* Nesting bound for dvm__run_pending_threads().  Each level is a Runnable that
 * blocked waiting for another one, and each costs C stack, so the queue is
 * allowed to unwrap a chain of waits but not an unbounded one. */
#define DVM_DRAIN_MAX_DEPTH 8

/* How many queued Runnables one drain may run before returning to its caller.
 * The old drain ran every due entry up to eight times over; this keeps a
 * comparable budget while taking the entries one at a time. */
#define DVM_DRAIN_MAX_RUNS 64

/* The emulator's own widget presentation layer: dispatches the clicks the
 * overlay collected and republishes the document when the view tree changed.
 * Runs from the pending-queue drain because that is this VM's main looper —
 * the thread every other posted callback already runs on. */
void dvm__ui_tick(struct dvm *vm);
/* getenv() for a literal name whose value never changes while the process
 * runs; see dvm.c. */
const char *dvm__env(const char *name);
/* Looper.setMessageLogging(): the dispatchers print around each message. */
void dvm_runtime_looper_log(struct dvm *vm, dvm_ref looper, bool begin, dvm_ref runnable);
int dvm_runtime_orphan_extras(const char **first);
void dvm__network_tick(struct dvm *vm);

/* Runs threads queued by Thread.start(); called when the VM returns to JNI. */
void dvm__run_pending_threads(struct dvm *vm);
uint64_t dvm__current_thread_id(struct dvm *vm);
/* Same queue, for a thread that is blocked waiting on another one: this form
 * is allowed to nest, because what it waits for is queued here too. */
/* Run whatever is due on the pending queue and answer how many ran.  A caller
 * that is about to block needs the count: "the queue is not empty" is not the
 * same as "there was work to do", and treating the two as one turns a blocking
 * wait into a spin whenever the queue holds only entries that are not due. */
int dvm__drain_for_wait(struct dvm *vm);
bool dvm__queue_runnable_at(struct dvm *vm, dvm_ref r, bool as_thread,
                            int64_t delay_ms);
/* LUNARIA_DVM_SCHED: scheduler-only tracing (what the pending queue ran, and
 * what a blocked wait was able to make progress on). */
bool dvm__sched_trace(void);
/* Same switch, filtered by class name: LUNARIA_DVM_SCHED=<substring>. */
bool dvm__sched_trace_for(const char *class_name);

/* How long a thread that parked waits before the queue retries it.  It is
 * blocked on something another thread has to produce, so the retry only has to
 * be frequent enough that the producer's result is picked up promptly. */
#define DVM_PARK_RETRY_MS 8
/* Monotonic milliseconds, for pending_due_ms. */
uint64_t dvm__now_ms(void);

/* The named SharedPreferences file, created on first use.  The store outlives
 * the objects handed to bytecode, so repeated lookups share one map. */
dvm_ref dvm_runtime_shared_prefs(struct dvm *vm, const char *name);

/* Context.getSystemService(): the one name↔manager-class mapping.  Every path
 * that answers getSystemService — bytecode (rt_context) and the JNI bridge —
 * resolves through these, so they cannot disagree about which services exist. */
struct dvm_system_service {
  const char *key;    /* "vibrator_manager" */
  const char *desc;   /* "Landroid/os/VibratorManager;" */
};
const struct dvm_system_service *dvm_runtime_system_services(size_t *count);
/* Matches a service key, a class descriptor or a bare class name. */
const struct dvm_system_service *dvm_runtime_find_system_service(const char *key);
/* The per-service singleton instance, created on first use. */
dvm_ref dvm_runtime_system_service(struct dvm *vm, const char *key, dvm_ref context);
/* Context.registerReceiver / unregisterReceiver / send*Broadcast on any
 * Context.  True when `method` was one of them (the result, or a pending
 * exception, is then the answer). */
bool dvm_runtime_context_broadcast(struct dvm *vm, const char *method,
                                   const char *sig, dvm_ref context,
                                   const union dvm_value *args, int nargs,
                                   union dvm_value *out);
bool dvm_runtime_deliver_broadcast(struct dvm *,dvm_ref,uint32_t,const char *,dvm_ref);
bool dvm_runtime_broadcast_wanted(struct dvm *,dvm_ref,uint32_t,const char *,dvm_ref);
int dvm_binder_broadcast(struct dvm *,dvm_ref,dvm_ref);

/* dvm_runtime.c: installs the built-in classes into a fresh VM. */
void dvm_runtime_install(struct dvm *vm);
void dvm_nsd_poll(struct dvm *vm);
void dvm_alarm_poll(struct dvm *vm);
void dvm_alarm_poll_at(struct dvm *vm, int64_t wall_ms, int64_t elapsed_ms);
void dvm_alarm_finish(struct dvm *vm);
void dvm_nsd_finish(struct dvm *vm);
void dvm_graphics_finish(struct dvm *vm);
void dvm_media_finish(struct dvm *vm);
/* Called by dvm.c when a class has no dex definition, before falling back to
 * the host stubs.  Returns NULL when the runtime has no built-in for it. */
struct dvm_class *dvm_runtime_define(struct dvm *vm, const char *desc);
struct dvm_class *dvm_runtime_shared_define(struct dvm *vm,const char *desc);
bool dvm_runtime_shared_class_exists(struct dvm *vm,const char *desc);
bool dvm_runtime_http_core_class(const char *desc);
bool dvm_runtime_http_optional_enabled(void);

/* A fresh Bundle containing only the installed application metadata. */
dvm_ref dvm_runtime_manifest_bundle(struct dvm *vm);

/* Host route providers update capabilities and notify filtered observers. */
bool dvm__media_router_update_types(struct dvm *vm, dvm_ref route, int types);

/* MessageFormat compiled pattern, shared with the runtime tests. */
enum luna_message_type {
  LUNA_MESSAGE_OBJECT, LUNA_MESSAGE_NUMBER, LUNA_MESSAGE_DATE,
  LUNA_MESSAGE_TIME, LUNA_MESSAGE_CHOICE
};
struct luna_message_element {
  size_t offset; /* UTF-16 offset in the literal text, not the source pattern. */
  int32_t argument;
  enum luna_message_type type;
  uint16_t *style;
  size_t style_length;
};
struct luna_message_pattern {
  uint16_t *literal;
  size_t literal_length;
  struct luna_message_element *elements;
  size_t count;
};
enum luna_message_error {
  LUNA_MESSAGE_OK, LUNA_MESSAGE_NULL, LUNA_MESSAGE_MEMORY,
  LUNA_MESSAGE_ARGUMENT, LUNA_MESSAGE_TYPE, LUNA_MESSAGE_BRACES
};
/* Output must be zero-initialized or previously compiled by this API.
 * Success replaces it; failure leaves it unchanged. Subformat style validation
 * belongs to the Number/Date/ChoiceFormat constructor, not this syntax layer.
 * Input and style strings are length-delimited: embedded NUL is significant. */
enum luna_message_error luna_message_compile(const uint16_t *text, size_t length,
    struct luna_message_pattern *out);
void luna_message_free(struct luna_message_pattern *pattern);

/* ---- android.database.sqlite over the host's SQLite (dvm_sqlite.c) ----
 * The tables have the layout of rt_method / rt_field rows and are NULL-terminated;
 * dvm_runtime.c wires them to the framework classes. */
struct dvm_sqlite_method {
  const char *name, *sig;
  dvm_builtin_fn fn;
  uint32_t access;
};

struct dvm_sqlite_field {
  const char *name, *type;
};

extern const struct dvm_sqlite_method dvm_sqlite_database_methods[];
extern const struct dvm_sqlite_method dvm_sqlite_session_methods[];
extern const struct dvm_sqlite_field dvm_sqlite_session_fields[];
extern const struct dvm_sqlite_field  dvm_sqlite_database_fields[];
extern const struct dvm_sqlite_method dvm_sqlite_cursor_methods[];
extern const struct dvm_sqlite_field  dvm_sqlite_cursor_fields[];
extern const struct dvm_sqlite_method dvm_sqlite_matrix_cursor_methods[];
extern const struct dvm_sqlite_method dvm_sqlite_matrix_row_builder_methods[];
extern const struct dvm_sqlite_method dvm_sqlite_open_params_methods[];
extern const struct dvm_sqlite_method dvm_sqlite_open_params_builder_methods[];
extern const struct dvm_sqlite_field  dvm_sqlite_open_params_fields[];
extern const struct dvm_sqlite_method dvm_sqlite_program_methods[];
extern const struct dvm_sqlite_method dvm_sqlite_statement_methods[];
extern const struct dvm_sqlite_method dvm_sqlite_query_cursor_methods[];
extern const struct dvm_sqlite_field  dvm_sqlite_program_fields[];
extern const struct dvm_sqlite_method dvm_sqlite_helper_methods[];
extern const struct dvm_sqlite_field  dvm_sqlite_helper_fields[];

/* Opens (creating when `flags` says so) a database and returns the
 * SQLiteDatabase object, or 0 with an SQLiteException pending.  `flags` are
 * SQLiteDatabase.OPEN_* / CREATE_IF_NECESSARY / ENABLE_WRITE_AHEAD_LOGGING. */
/* Shared platform settings; read() returns a malloc'd value, including null
 * for a present SQL NULL. Query returns the requested framework columns. */
bool dvm_settings_read(struct dvm *,const char *,const char *,char **,bool *);
bool dvm_settings_write(struct dvm *,const char *,const char *,const char *,bool,int *);
dvm_ref dvm_settings_query(struct dvm *,const char *,const char *,dvm_ref,const char *);

dvm_ref dvm_sqlite_open(struct dvm *vm, const char *path, int flags);

/* Removes a database file and its -journal/-wal/-shm companions. */
bool dvm_sqlite_delete_files(const char *path);

/* The file a database name refers to (Context.getDatabasePath). */
void dvm_sqlite_database_path(const char *name, char *path, size_t cap);

/* Enumerate references stored in native collection payloads. */
void dvm_runtime_visit_payload_refs(const struct dvm_object *object,
                                    void (*visit)(dvm_ref,void *),void *context);
void dvm_runtime_visit_native_refs(struct dvm *vm,void (*visit)(dvm_ref,void *),void *context);
bool dvm_runtime_payload_has_external_roots(const struct dvm_object *object);
size_t dvm_runtime_payload_bytes(const struct dvm_object *object);
bool dvm_runtime_enqueue_discovered_reference(struct dvm *vm, dvm_ref ref);

void dvm_keep_managed(struct dvm *vm,dvm_ref ref);

/* Collection (dvm_jni.c). The slot of `ref` whatever its state; NULL out of range. */
struct dvm_object *dvm__heap_slot(struct dvm *vm, dvm_ref ref);
void dvm__heap_free(struct dvm *vm, dvm_ref ref);
size_t dvm__object_bytes(const struct dvm_object *object);
/* The stack and registers of every thread that has been inside the VM. */
void dvm__visit_thread_stacks(void (*visit)(const void *, size_t, void *), void *context);

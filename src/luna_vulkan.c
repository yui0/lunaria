/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Vulkan for A64 guests: the guest's libvulkan.so is the host's.
 *
 * Guest and host share an address space (identity VA) and AArch64 and x86-64
 * lay out every Vulkan structure the same way (LP64, natural alignment), so
 * almost every command is a straight call: its arguments are read out of the
 * AAPCS64 registers and stack, and the host function is called with them.
 * Each command gets a host-call trampoline (see HostCallFn in arm_exec.h);
 * the table of commands and of argument counts is generated from
 * vk.xml (scripts/gen_vk_commands.py -> luna_vulkan_cmds.h).
 *
 * What cannot be passed through is handled here:
 *  - VkAllocationCallbacks are guest code the driver cannot call: always null.
 *  - Debug callbacks likewise: messengers are accepted and never called.
 *  - Presentation.  An Android surface is an ANativeWindow the host has never
 *    heard of, and the host window belongs to the compositor.  So surfaces and
 *    swapchains are emulated: swapchain images are ordinary images, and a
 *    present queues a copy of the image to host memory and a thread hands it to
 *    the compositor when it is done (borrowed for FIFO presentation, copied for
 *    immediate presentation).
 *  - The extension lists: the host's platform-surface extensions become
 *    VK_KHR_android_surface, and what the host cannot back is not offered.
 *  - Memory the guest maps is declared to the guest's address-space table, so
 *    the SVCs that check a guest pointer accept it.
 *
 * Enabled by default when the host has a Vulkan driver.  LUNARIA_VULKAN=0
 * disables the bridge explicitly.
 */
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>

/* vkMapMemory2 / VkMemoryMapInfo landed in Vulkan 1.4 (from VK_KHR_map_memory2).
 * Distro headers on older hosts (e.g. Ubuntu 22.04 / Orange Pi images) stop at
 * 1.3 and lack the core names; provide a layout-compatible stand-in so this
 * file still builds.  The trampoline only needs memory/offset/size. */
#if !defined(VK_VERSION_1_4) && !defined(VK_KHR_map_memory2)
typedef struct VkMemoryMapInfo {
  VkStructureType sType;
  const void *pNext;
  VkMemoryMapFlags flags;
  VkDeviceMemory memory;
  VkDeviceSize offset;
  VkDeviceSize size;
} VkMemoryMapInfo;
typedef VkResult(VKAPI_PTR *PFN_vkMapMemory2)(VkDevice device,
    const VkMemoryMapInfo *pMemoryMapInfo,
    void **ppData);
#elif !defined(VK_VERSION_1_4) && defined(VK_KHR_map_memory2)
typedef VkMemoryMapInfoKHR VkMemoryMapInfo;
typedef PFN_vkMapMemory2KHR PFN_vkMapMemory2;
#endif

#include "lunaria_os.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "arm_exec.h"
#include "luna_boot.h"
#include "luna_qfkey.h"

/* ---- the command table -------------------------------------------------- */

enum { LVK_GLOBAL, LVK_INSTANCE, LVK_DEVICE };
enum { LVK_RET_VOID, LVK_RET_RESULT, LVK_RET_PFN, LVK_RET_INT };

struct lvk_cmd {
  uint16_t name_offset;
  uint8_t n_int, n_float;
  int8_t alloc;          /* integer index of pAllocator, or -1 */
  uint8_t level : 4, ret : 4;
};

#include "luna_vulkan_cmds.h"

#define NCMD (sizeof lvk_cmds / sizeof lvk_cmds[0])

static const char *cmd_name(unsigned i)
{
  return (const char *)&lvk_names + lvk_cmds[i].name_offset;
}

/* The generic call below relies on the host ABI assigning integer arguments
 * in order (and float arguments in a separate bank on SysV x86-64 / AArch64;
 * on Win64 x86-64, the 5 commands with float parameters use explicit handlers
 * below so every command going through vk_generic/vk_extended is integer-only). */
#if defined(__x86_64__) || defined(__aarch64__)
#define LVK_ABI_OK 1
#else
#define LVK_ABI_OK 0
#endif

/* ---- state -------------------------------------------------------------- */

static void *g_lib;

/* Copy the OS loader address into its typed Vulkan function pointer. */
static PFN_vkVoidFunction lib_fn(const char *name)
{
  PFN_vkVoidFunction f;
  void *p = luna_os_library_symbol(g_lib, name);
  memcpy(&f, &p, sizeof f);
  return f;
}
static PFN_vkGetInstanceProcAddr g_gipa;
static bool g_ok;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static _Atomic(VkInstance) g_instance;
static _Atomic(PFN_vkVoidFunction) g_fn[NCMD];  /* host function, resolved */
static _Atomic(uint64_t) g_tramp[NCMD];         /* guest trampoline        */
/* One byte per command. Index zero dispatches ordinary host functions. */
struct vk_handler {
  enum lvk_command command;
  HostCallFn fn;
};
static const struct vk_handler *g_handlers;
static uint8_t g_handler_index[NCMD];
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

/* The generated FNV-1a table stores command index + 1, zero ends a probe. */
static int cmd_index(const char *name)
{
  if (!name) return -1;
  uint32_t hash = 2166136261u;
  for (const unsigned char *s = (const unsigned char *)name; *s; ++s)
    hash = (hash ^ *s) * 16777619u;
  const size_t count = sizeof lvk_name_index / sizeof *lvk_name_index;
  size_t pos = hash % count;
  while (lvk_name_index[pos]) {
    int i = lvk_name_index[pos] - 1;
    if (!strcmp(cmd_name(i), name)) return i;
    if (++pos == count) pos = 0;
  }
  return -1;
}

static PFN_vkVoidFunction host_fn_at(int i)
{
  PFN_vkVoidFunction f = atomic_load_explicit(&g_fn[i], memory_order_acquire);
  if (f) return f;
  VkInstance inst = lvk_cmds[i].level == LVK_GLOBAL
                    ? VK_NULL_HANDLE : atomic_load(&g_instance);
  f = g_gipa(inst, cmd_name(i));
  if (!f) f = lib_fn(cmd_name(i));
  if (f) atomic_store_explicit(&g_fn[i], f, memory_order_release);
  return f;
}

#define HOST(name) ((PFN_##name)host_fn_at(LVK_##name))

static uint64_t vk_ret(VkResult r) {
  return (uint64_t)(int64_t)r;
}

/* ---- the generic call --------------------------------------------------- */

typedef uint64_t (*lvk_regs_fn)(uint64_t, uint64_t, uint64_t, uint64_t,
                                uint64_t, uint64_t, uint64_t, uint64_t);

typedef uint64_t (*lvk_any_fn)(float, float, float, float, float, float,
                               float, float,
                               uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t, uint64_t, uint64_t, uint64_t);

#ifdef _WIN32
typedef uint64_t (*lvk_win64_any_fn)(uint64_t, uint64_t, uint64_t, uint64_t,
                                     uint64_t, uint64_t, uint64_t, uint64_t,
                                     uint64_t, uint64_t, uint64_t, uint64_t,
                                     uint64_t, uint64_t, uint64_t, uint64_t);
#endif

/* Keep the stack and floating-point scratch space off the common path. */
static __attribute__((noinline)) uint64_t vk_extended(const HostCallArgs *a, const struct lvk_cmd *c,
                                                      PFN_vkVoidFunction fn)
{
  uint64_t x[16];
  memcpy(x, a->x, sizeof a->x);
  memset(x + 8, 0, sizeof a->x);
  if (c->n_int > 8)
    memcpy(x + 8, (const void *)(uintptr_t)a->sp, (c->n_int - 8) * sizeof *x);
  if (c->alloc >= 0) x[c->alloc] = 0;
#ifdef _WIN32
  return ((lvk_win64_any_fn)fn)(x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7],
                                x[8], x[9], x[10], x[11], x[12], x[13], x[14], x[15]);
#else
  float f[8] = {0};
  for (unsigned i = 0; i < c->n_float; ++i) {
    uint32_t bits = (uint32_t)a->v[i];
    memcpy(&f[i], &bits, sizeof bits);
  }
  return ((lvk_any_fn)fn)(f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7],
                          x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7],
                          x[8], x[9], x[10], x[11], x[12], x[13], x[14], x[15]);
#endif
}

static void vk_generic(HostCallArgs *a, uintptr_t idx)
{
  const struct lvk_cmd *c = &lvk_cmds[idx];
  PFN_vkVoidFunction fn = host_fn_at((int)idx);
  if (!fn) {
    static _Atomic(int) said;
    if (atomic_fetch_add(&said, 1) < 16)
      fprintf(stderr, "[vulkan] %s: the host has no such function\n", cmd_name(idx));
    a->ret = c->ret == LVK_RET_RESULT
             ? vk_ret(VK_ERROR_EXTENSION_NOT_PRESENT) : 0;
    return;
  }
  /* A null allocator already has the required host value. */
  const uint64_t *x = a->x;
  if (c->n_int <= 8 && !c->n_float && (c->alloc < 0 || !x[c->alloc]))
    a->ret = ((lvk_regs_fn)fn)(x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7]);
  else
    a->ret = vk_extended(a, c, fn);
}

/* Queue nodes are immutable after registration and live until device
 * destruction, which Vulkan requires the caller to synchronize externally.
 * Never hold the registry mutex across a driver call or a queue wait. */
struct lvk_queue {
  VkQueue handle;
  uint32_t family;
  unsigned slot;
  pthread_mutex_t mu;
  struct lvk_queue *next;
};
#define MAX_DEVICES 8
enum { MEMORY_SLOTS = 32, MEMORY_PROBES = 8 };
struct memory_slot {
  _Atomic(VkDeviceMemory) mem;
  VkDeviceSize size;
};
struct memory_types {
  uint32_t visible, local, readback, cached;
};
struct lvk_device {
  _Atomic(VkDevice) dev;
  VkPhysicalDevice pd;
  _Atomic(struct lvk_queue *) queues;
  _Atomic(struct lvk_queue *) graphics; /* Published once, possibly after swapchain creation. */
  _Atomic(VkQueue) overflow; /* Last overflow handle, never a borrowed node. */
  atomic_bool multiple_overflow, untracked;
  struct memory_types types;
  _Atomic(struct memory_slot *) memory;
};
static struct lvk_device g_devs[MAX_DEVICES];
static pthread_mutex_t g_untracked_mu = PTHREAD_MUTEX_INITIALIZER;

/* Publish the handle last. Vulkan callers keep their device alive through
 * each operation. Only writers under g_mu may look up an empty slot. */
static struct lvk_device *device_of(VkDevice dev)
{
  for (int i = 0; i < MAX_DEVICES; ++i)
    if (atomic_load_explicit(&g_devs[i].dev, memory_order_acquire) == dev)
      return &g_devs[i];
  return NULL;
}

/* Publish once under g_mu for all submit threads. A matching live handle
 * pins the queue and its slot until externally synchronized device teardown.
 * Unrelated readers only inspect the atomic key, never the queue pointer. */
enum { QUEUE_SLOTS = 16 };
static struct {
  atomic_uintptr_t handle;
  struct lvk_queue *queue;
} g_queue_slots[QUEUE_SLOTS];

static void publish_queue(struct lvk_queue *q)
{
  unsigned i = 0;
  while (i < QUEUE_SLOTS && atomic_load_explicit(&g_queue_slots[i].handle, memory_order_acquire))
    ++i;
  q->slot = i;
  if (i == QUEUE_SLOTS) return;
  g_queue_slots[i].queue = q;
  atomic_store_explicit(&g_queue_slots[i].handle, (uintptr_t)q->handle, memory_order_release);
}

/* A caller with a live device may walk its immutable queue list directly.
 * A search across unrelated devices still needs g_mu to prevent teardown. */
static struct lvk_queue *queue_before(struct lvk_queue *q, VkQueue handle, struct lvk_queue *stop)
{
  for (; q != stop; q = q->next)
    if (q->handle == handle) return q;
  return NULL;
}

static struct lvk_queue *device_queue(struct lvk_device *d, VkQueue handle)
{
  return queue_before(atomic_load_explicit(&d->queues, memory_order_acquire), handle, NULL);
}

static struct lvk_queue *find_queue(VkQueue handle)
{
  if (!handle) return NULL;
  for (unsigned i = 0; i < QUEUE_SLOTS; ++i)
    if (atomic_load_explicit(&g_queue_slots[i].handle, memory_order_acquire) == (uintptr_t)handle)
      return g_queue_slots[i].queue;

  /* One overflow queue is covered by its cached handle. Only devices
   * with more than one can require a cross-device list search. */
  bool search = false;
  for (int i = 0; i < MAX_DEVICES; ++i) {
    VkQueue cached = atomic_load_explicit(&g_devs[i].overflow, memory_order_acquire);
    if (cached == handle) return device_queue(&g_devs[i], handle);
    if (cached && atomic_load_explicit(&g_devs[i].multiple_overflow, memory_order_relaxed)) search = true;
  }
  if (!search) return NULL;

  struct lvk_queue *q = NULL;
  pthread_mutex_lock(&g_mu);
  for (int i = 0; i < MAX_DEVICES; ++i) {
    struct lvk_device *d = &g_devs[i];
    if (d->multiple_overflow && (q = device_queue(d, handle))) {
      atomic_store_explicit(&d->overflow, handle, memory_order_release);
      break;
    }
  }
  pthread_mutex_unlock(&g_mu);
  return q;
}

static void h_queue_call(HostCallArgs *a, uintptr_t idx)
{
  PFN_vkVoidFunction fn = host_fn_at((int)idx);
  if (!fn) {
    a->ret = vk_ret(VK_ERROR_EXTENSION_NOT_PRESENT);
    return;
  }
  VkQueue queue = (VkQueue)(uintptr_t)a->x[0];
  struct lvk_queue *q = find_queue(queue);
  pthread_mutex_t *mu = q ? &q->mu : &g_untracked_mu;
  uint32_t count = (uint32_t)a->x[1];
  const void *infos = (const void *)(uintptr_t)a->x[2];
  VkFence fence = (VkFence)(uintptr_t)a->x[3];
  VkResult result;
  pthread_mutex_lock(mu);
  if (idx == LVK_vkQueueWaitIdle) result = ((PFN_vkQueueWaitIdle)fn)(queue);
  else if (idx == LVK_vkQueueSubmit) result = ((PFN_vkQueueSubmit)fn)(queue, count, infos, fence);
  else if (idx == LVK_vkQueueBindSparse) result = ((PFN_vkQueueBindSparse)fn)(queue, count, infos, fence);
  else result = ((PFN_vkQueueSubmit2KHR)fn)(queue, count, infos, fence);
  pthread_mutex_unlock(mu);
  a->ret = vk_ret(result);
}

static VkResult queue_submit(VkQueue queue, pthread_mutex_t *mu, PFN_vkQueueSubmit submit,
                             uint32_t count, const VkSubmitInfo *infos, VkFence fence)
{
  pthread_mutex_lock(mu);
  VkResult result = submit(queue, count, infos, fence);
  pthread_mutex_unlock(mu);
  return result;
}

static void h_device_wait_idle(HostCallArgs *a, uintptr_t idx)
{
  PFN_vkDeviceWaitIdle wait = (PFN_vkDeviceWaitIdle)host_fn_at((int)idx);
  if (!wait) {
    a->ret = vk_ret(VK_ERROR_EXTENSION_NOT_PRESENT);
    return;
  }
  VkDevice dev = (VkDevice)(uintptr_t)a->x[0];
  /* Registration only prepends fully initialized nodes. The caller keeps
   * this device alive, so the snapshot is stable throughout the wait. */
  struct lvk_device *d = device_of(dev);
  bool fallback = !d || atomic_load(&d->untracked);
  struct lvk_queue *head = d ? atomic_load(&d->queues) : NULL;

  /* Every device wait takes its queues in the same list order. */
  for (struct lvk_queue *q = head; q; q = q->next) pthread_mutex_lock(&q->mu);
  if (fallback) pthread_mutex_lock(&g_untracked_mu);
  a->ret = vk_ret(wait(dev));
  if (fallback) pthread_mutex_unlock(&g_untracked_mu);
  for (struct lvk_queue *q = head; q; q = q->next) pthread_mutex_unlock(&q->mu);
}

/* ---- trampolines and proc addresses ------------------------------------ */

/* LUNARIA_TRACE_VK=2: the name of every non-recording command the guest
 * issues, with its result.  Command-buffer recording (vkCmd*) is skipped; it
 * is the bulk of the traffic and says nothing about setup. */
static bool g_trace_frames, g_trace_calls;
static unsigned g_trace_skip;

static HostCallFn handler_at(uintptr_t idx)
{
  return g_handlers[g_handler_index[idx]].fn;
}

static bool waits_on_host(int i)
{
  return i == LVK_vkWaitForFences || i == LVK_vkWaitSemaphores || i == LVK_vkWaitSemaphoresKHR;
}

static bool needs_host_symbol(int i)
{
  HostCallFn fn = handler_at(i);
  return fn == vk_generic || fn == h_queue_call || waits_on_host(i);
}

static void vk_traced_call(HostCallArgs *a, uintptr_t idx)
{
  const char *name = cmd_name(idx);
  handler_at(idx)(a, idx);
  if (strncmp(name, "vkCmd", 5) != 0) {
    static _Atomic(unsigned) n;
    const unsigned k = atomic_fetch_add_explicit(&n, 1, memory_order_relaxed);
    if (k >= g_trace_skip && k - g_trace_skip < 3000)
      fprintf(stderr, "[vk] %s -> %d\n", name, (int)a->ret);
  }
}

static uint64_t tramp_at(int i)
{
  uint64_t t = atomic_load_explicit(&g_tramp[i], memory_order_acquire);
  if (t) return t;
  /* Allocating guest code must not block the device and queue registry. */
  static pthread_mutex_t tramp_mu = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock(&tramp_mu);
  t = atomic_load_explicit(&g_tramp[i], memory_order_relaxed);
  if (!t) {
    const bool parks = waits_on_host(i) || i == LVK_vkAcquireNextImageKHR || i == LVK_vkAcquireNextImage2KHR;
    const unsigned flags = HOSTCALL_LOCKFREE | (parks ? HOSTCALL_PARKS : 0u) |
                           (lvk_cmds[i].n_float ? HOSTCALL_FLOATS : 0u);
    t = luna_host_call_tramp(cmd_name(i),
                             g_trace_calls ? vk_traced_call : handler_at(i),
                             (uintptr_t)i, flags);
    atomic_store_explicit(&g_tramp[i], t, memory_order_release);
  }
  pthread_mutex_unlock(&tramp_mu);
  return t;
}

/* vkGet{Instance,Device}ProcAddr: a trampoline for what the host has, and
 * null for what it does not — the answer the application acts on. */
static uint64_t proc_addr(VkInstance inst, VkDevice dev, const char *name)
{
  const int i = cmd_index(name);
  if (i < 0) return 0;
  /* vkGetDeviceProcAddr answers only for device-level commands. */
  if (dev && lvk_cmds[i].level != LVK_DEVICE) return 0;
  if (needs_host_symbol(i)) {
    PFN_vkVoidFunction f;
    if (dev) {
      PFN_vkGetDeviceProcAddr gdpa = HOST(vkGetDeviceProcAddr);
      f = gdpa ? gdpa(dev, name) : NULL;
    } else {
      f = g_gipa(inst, name);
    }
    if (!f) return 0;
  }
  return tramp_at(i);
}

static void h_get_instance_proc_addr(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  a->ret = proc_addr((VkInstance)(uintptr_t)a->x[0], VK_NULL_HANDLE,
                     (const char *)(uintptr_t)a->x[1]);
}

static void h_get_device_proc_addr(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  a->ret = proc_addr(VK_NULL_HANDLE, (VkDevice)(uintptr_t)a->x[0],
                     (const char *)(uintptr_t)a->x[1]);
}

/* ---- enumeration -------------------------------------------------------- */

/* The two-call idiom: a count, then up to that many elements. */
static VkResult fill_array(uint32_t *count, void *dst, const void *src,
                           uint32_t n, size_t elem)
{
  if (!count) return VK_ERROR_INITIALIZATION_FAILED;
  if (!dst) {
    *count = n;
    return VK_SUCCESS;
  }
  const uint32_t k = *count < n ? *count : n;
  memcpy(dst, src, (size_t)k * elem);
  *count = k;
  return k < n ? VK_INCOMPLETE : VK_SUCCESS;
}

static bool name_in(const char *name, const char *const *list)
{
  for (; *list; ++list)
    if (!strcmp(name, *list)) return true;
  return false;
}

/* Instance extensions an Android device has and this bridge can back. */
static const char *const k_instance_ext[] = {
  "VK_KHR_surface",
  "VK_KHR_get_physical_device_properties2",
  "VK_KHR_get_surface_capabilities2",
  "VK_KHR_external_memory_capabilities",
  "VK_KHR_external_semaphore_capabilities",
  "VK_KHR_external_fence_capabilities",
  "VK_KHR_device_group_creation",
  "VK_EXT_debug_utils",
  "VK_EXT_debug_report",
  NULL,
};

/* Device extensions that belong to the host's own display, or to a
 * swapchain feature the emulated swapchain does not have. */
static const char *const k_device_ext_drop[] = {
  "VK_KHR_display_swapchain", "VK_EXT_display_control",
  "VK_KHR_present_id", "VK_KHR_present_wait",
  "VK_KHR_present_id2", "VK_KHR_present_wait2",
  "VK_EXT_swapchain_maintenance1", "VK_KHR_swapchain_maintenance1",
  "VK_KHR_swapchain_mutable_format", "VK_EXT_full_screen_exclusive",
  "VK_KHR_incremental_present", "VK_KHR_shared_presentable_image",
  "VK_EXT_hdr_metadata", "VK_AMD_display_native_hdr",
  "VK_EXT_physical_device_drm", "VK_NV_present_barrier",
  "VK_EXT_present_mode_fifo_latest_ready", "VK_GOOGLE_display_timing",
  NULL,
};

/* Reuse the caller's storage when it fits the unfiltered list. */
static bool host_extensions(VkPhysicalDevice pd, uint32_t *n,
                            VkExtensionProperties **list, uint32_t capacity)
{
  PFN_vkEnumerateInstanceExtensionProperties instance =
    pd ? NULL : HOST(vkEnumerateInstanceExtensionProperties);
  PFN_vkEnumerateDeviceExtensionProperties device =
    pd ? HOST(vkEnumerateDeviceExtensionProperties) : NULL;
  *n = 0;
  if (!instance && !device) return false;

  uint32_t count = 0;
  VkResult r = device ? device(pd, NULL, &count, NULL) : instance(NULL, &count, NULL);
  if (r != VK_SUCCESS) return false;
  if (!count) return true;
  VkExtensionProperties *out = *list;
  VkExtensionProperties *p = count <= capacity ? out : calloc(count, sizeof *p);
  if (!p) return false;
  r = device ? device(pd, NULL, &count, p) : instance(NULL, &count, p);
  if (r < 0) {
    if (p != out) free(p);
    return false;
  }
  *n = count;
  *list = p;
  return true;
}

static bool ext_listed(const VkExtensionProperties *p, uint32_t n,
                       const char *name)
{
  for (uint32_t i = 0; i < n; ++i)
    if (!strcmp(p[i].extensionName, name)) return true;
  return false;
}

static VkResult enumerate_extensions(VkPhysicalDevice pd, const char *layer,
                                     uint32_t *count, VkExtensionProperties *out)
{
  if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
  if (!count) return VK_ERROR_INITIALIZATION_FAILED;
  uint32_t capacity = out ? *count : 0, n, kept = 0;
  VkExtensionProperties *host = out;
  if (!host_extensions(pd, &n, &host, capacity) && pd) return VK_ERROR_INITIALIZATION_FAILED;
  bool swapchain = false;
  for (uint32_t i = 0; i < n; ++i) {
    const char *name = host[i].extensionName;
    if (pd ? name_in(name, k_device_ext_drop) : !name_in(name, k_instance_ext)) continue;
    if (pd && !strcmp(name, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) swapchain = true;
    if (kept < capacity && &out[kept] != &host[i]) out[kept] = host[i];
    ++kept;
  }
  if (host != out) free(host);
  if (!swapchain) {
    if (kept < capacity)
      out[kept] = pd ? (VkExtensionProperties){VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_SWAPCHAIN_SPEC_VERSION}
                     : (VkExtensionProperties){VK_KHR_ANDROID_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_SPEC_VERSION};
    ++kept;
  }
  if (out && kept > capacity) return VK_INCOMPLETE;
  *count = kept;
  return VK_SUCCESS;
}

static void h_enum_instance_ext(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  a->ret = vk_ret(enumerate_extensions(NULL, (const char *)(uintptr_t)a->x[0],
                    (uint32_t *)(uintptr_t)a->x[1], (VkExtensionProperties *)(uintptr_t)a->x[2]));
}

static void h_enum_instance_layers(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  uint32_t *count = (uint32_t *)(uintptr_t)a->x[0];
  if (count) *count = 0;
  a->ret = vk_ret(VK_SUCCESS);
}

static void h_enum_device_layers(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  uint32_t *count = (uint32_t *)(uintptr_t)a->x[1];
  if (count) *count = 0;
  a->ret = vk_ret(VK_SUCCESS);
}

static void h_enum_device_ext(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  a->ret = vk_ret(enumerate_extensions((VkPhysicalDevice)(uintptr_t)a->x[0],
                    (const char *)(uintptr_t)a->x[1], (uint32_t *)(uintptr_t)a->x[2],
                    (VkExtensionProperties *)(uintptr_t)a->x[3]));
}

/* ---- instance and device ------------------------------------------------ */

/* pNext entries whose contents are guest code (debug callbacks), unlinked
 * for the duration of one call and put back after it. */
struct unlinked {
  VkBaseOutStructure *prev;
  VkBaseOutStructure *node;
};

static int unlink_callbacks(const void **head, struct unlinked *u, int max)
{
  int n = 0;
  VkBaseOutStructure *prev = NULL;
  VkBaseOutStructure *cur = (VkBaseOutStructure *)*head;
  while (cur && n < max) {
    VkBaseOutStructure *next = cur->pNext;
    if (cur->sType == VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT ||
        cur->sType == VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT) {
      u[n].prev = prev;
      u[n].node = cur;
      ++n;
      if (prev) prev->pNext = next;
      else *head = next;
    } else {
      prev = cur;
    }
    cur = next;
  }
  return n;
}

static void relink(struct unlinked *u, int n)
{
  /* In reverse, so each node goes back between the two it came from. */
  for (int i = n - 1; i >= 0; --i)
    if (u[i].prev) u[i].prev->pNext = u[i].node;
}

/* The Android surface is implemented locally. Defer the host query until
 * the first extension that might actually need driver support. */
static uint32_t filter_extensions(VkPhysicalDevice pd, const char *const *requested,
                                  uint32_t count, const char **names, uint32_t capacity)
{
  uint32_t i = 0;
  while (!pd && i < count && !strcmp(requested[i], VK_KHR_ANDROID_SURFACE_EXTENSION_NAME))
    ++i;
  if (i == count) return 0;

  uint32_t n, kept = 0;
  VkExtensionProperties *host = NULL;
  host_extensions(pd, &n, &host, 0);
  for (; i < count && kept < capacity; ++i) {
    const char *e = requested[i];
    if (!pd && !strcmp(e, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME)) continue;
    if (ext_listed(host, n, e)) names[kept++] = e;
    else fprintf(stderr, "[vulkan] %s: %s dropped (not on the host)\n",
                 pd ? "vkCreateDevice" : "vkCreateInstance", e);
  }
  free(host);
  return kept;
}

static void h_create_instance(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  const VkInstanceCreateInfo *ci = (const VkInstanceCreateInfo *)(uintptr_t)a->x[0];
  VkInstance *out = (VkInstance *)(uintptr_t)a->x[2];
  if (!ci || !out) {
    a->ret = vk_ret(VK_ERROR_INITIALIZATION_FAILED);
    return;
  }
  uint32_t count = ci->enabledExtensionCount;
  uint32_t capacity = count < 64 ? count : 64;
  const char *names[capacity ? capacity : 1];
  uint32_t k = filter_extensions(VK_NULL_HANDLE, ci->ppEnabledExtensionNames, count, names, capacity);
  VkInstanceCreateInfo c = *ci;
  c.enabledExtensionCount = k;
  c.ppEnabledExtensionNames = names;
  c.enabledLayerCount = 0;
  c.ppEnabledLayerNames = NULL;
  struct unlinked u[8];
  const int nu = unlink_callbacks(&c.pNext, u, 8);
  PFN_vkCreateInstance create = HOST(vkCreateInstance);
  const VkResult r = create ? create(&c, NULL, out) : VK_ERROR_INITIALIZATION_FAILED;
  relink(u, nu);
  if (r == VK_SUCCESS) atomic_store(&g_instance, *out);
  fprintf(stderr, "[vulkan] vkCreateInstance -> %d (%u extensions)\n", (int)r, k);
  a->ret = vk_ret(r);
}

static void h_destroy_instance(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkInstance inst = (VkInstance)(uintptr_t)a->x[0];
  PFN_vkDestroyInstance destroy = HOST(vkDestroyInstance);
  if (destroy && inst) destroy(inst, NULL);
  VkInstance cur = inst;
  atomic_compare_exchange_strong(&g_instance, &cur, VK_NULL_HANDLE);
}

static bool family_has_graphics(VkPhysicalDevice pd, uint32_t family)
{
  PFN_vkGetPhysicalDeviceQueueFamilyProperties props =
    HOST(vkGetPhysicalDeviceQueueFamilyProperties);
  if (!props || !pd || family >= 64) return false;
  /* Vulkan writes at most n entries and returns the number written. */
  uint32_t n = family + 1;
  VkQueueFamilyProperties p[n];
  props(pd, &n, p);
  return family < n && (p[family].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
}

/* Memory type flags are fixed for the lifetime of a physical device. */
static struct memory_types memory_types_for(VkPhysicalDevice pd)
{
  PFN_vkGetPhysicalDeviceMemoryProperties get = HOST(vkGetPhysicalDeviceMemoryProperties);
  if (!get) return (struct memory_types){.visible = UINT32_MAX};
  VkPhysicalDeviceMemoryProperties mp;
  get(pd, &mp);
  struct memory_types types = {0};
  for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
    VkMemoryPropertyFlags flags = mp.memoryTypes[i].propertyFlags;
    uint32_t bit = 1u << i;
    if (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) types.local |= bit;
    if (!(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
    types.visible |= bit;
    if (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) types.readback |= bit;
    if (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) types.cached |= bit;
  }
  return types;
}

static void h_create_device(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkPhysicalDevice pd = (VkPhysicalDevice)(uintptr_t)a->x[0];
  const VkDeviceCreateInfo *ci = (const VkDeviceCreateInfo *)(uintptr_t)a->x[1];
  VkDevice *out = (VkDevice *)(uintptr_t)a->x[3];
  if (!ci || !out) {
    a->ret = vk_ret(VK_ERROR_INITIALIZATION_FAILED);
    return;
  }
  uint32_t count = ci->enabledExtensionCount;
  uint32_t capacity = count < 256 ? count : 256;
  const char *names[capacity ? capacity : 1];
  uint32_t k = filter_extensions(pd, ci->ppEnabledExtensionNames, count, names, capacity);
  VkDeviceCreateInfo c = *ci;
  c.enabledExtensionCount = k;
  c.ppEnabledExtensionNames = names;
  c.enabledLayerCount = 0;
  c.ppEnabledLayerNames = NULL;
  PFN_vkCreateDevice create = HOST(vkCreateDevice);
  const VkResult r = create ? create(pd, &c, NULL, out) : VK_ERROR_INITIALIZATION_FAILED;
  if (r == VK_SUCCESS) {
    struct memory_types types = memory_types_for(pd);
    pthread_mutex_lock(&g_mu);
    struct lvk_device *d = device_of(VK_NULL_HANDLE);
    if (d) {
      d->pd = pd;
      d->types = types;
      atomic_store_explicit(&d->dev, *out, memory_order_release);
    }
    pthread_mutex_unlock(&g_mu);
    arm_exec_vulkan_started();
  }
  fprintf(stderr, "[vulkan] vkCreateDevice -> %d (%u extensions)\n", (int)r, k);
  a->ret = vk_ret(r);
}

static void free_queue(struct lvk_queue *q)
{
  pthread_mutex_destroy(&q->mu);
  free(q);
}

static void h_destroy_device(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkDevice dev = (VkDevice)(uintptr_t)a->x[0];
  if (!dev) return;
  PFN_vkDestroyDevice destroy = HOST(vkDestroyDevice);
  struct lvk_device *d = device_of(dev);
  struct lvk_queue *q = d ? d->queues : NULL;
  if (d) {
    /* Drain cross-device searches before detaching the list. */
    if (atomic_load_explicit(&d->multiple_overflow, memory_order_relaxed)) {
      pthread_mutex_lock(&g_mu);
      d->multiple_overflow = false;
      pthread_mutex_unlock(&g_mu);
    }
    atomic_store_explicit(&d->overflow, VK_NULL_HANDLE, memory_order_release);
    d->queues = NULL;
    d->graphics = NULL;
    free(d->memory);
    d->memory = NULL;
    d->untracked = false;
    /* Publish the free slot last, after all writes to this device. */
    atomic_store_explicit(&d->dev, VK_NULL_HANDLE, memory_order_release);
  }
  while (q) {
    struct lvk_queue *next = q->next;
    if (q->slot < QUEUE_SLOTS)
      atomic_store_explicit(&g_queue_slots[q->slot].handle, 0, memory_order_release);
    free_queue(q);
    q = next;
  }
  if (destroy) destroy(dev, NULL);
}

static void note_queue(VkDevice dev, uint32_t family, VkQueue handle)
{
  if (!dev || !handle) return;
  struct lvk_device *d = device_of(dev);
  if (!d || atomic_load(&d->untracked)) return;
  struct lvk_queue *seen = atomic_load_explicit(&d->queues, memory_order_acquire);
  if (queue_before(seen, handle, NULL)) return;

  const bool graphics = !atomic_load(&d->graphics) && family_has_graphics(d->pd, family);
  struct lvk_queue *fresh = malloc(sizeof *fresh);
  if (fresh && pthread_mutex_init(&fresh->mu, NULL)) {
    free(fresh);
    fresh = NULL;
  }

  /* Registration only prepends. Recheck just the nodes added while
   * allocating, usually none, under the registry lock. */
  pthread_mutex_lock(&g_mu);
  struct lvk_queue *head = d->queues;
  if (d->untracked || queue_before(head, handle, seen)) {
    pthread_mutex_unlock(&g_mu);
    if (fresh) free_queue(fresh);
    return;
  }
  if (!fresh) {
    d->untracked = true;
  } else {
    fresh->handle = handle;
    fresh->family = family;
    fresh->next = head;
    publish_queue(fresh);
    if (fresh->slot == QUEUE_SLOTS) {
      if (d->overflow) d->multiple_overflow = true;
      atomic_store_explicit(&d->overflow, handle, memory_order_release);
    }
    if (graphics && !d->graphics) atomic_store(&d->graphics, fresh);
    /* A concurrent registration can return as soon as it sees this list. */
    atomic_store_explicit(&d->queues, fresh, memory_order_release);
  }
  pthread_mutex_unlock(&g_mu);
}

static void h_get_device_queue(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkDevice dev = (VkDevice)(uintptr_t)a->x[0];
  const uint32_t family = (uint32_t)a->x[1];
  VkQueue *out = (VkQueue *)(uintptr_t)a->x[3];
  PFN_vkGetDeviceQueue get = HOST(vkGetDeviceQueue);
  if (get && out) {
    get(dev, family, (uint32_t)a->x[2], out);
    note_queue(dev, family, *out);
  }
}

static void h_get_device_queue2(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkDevice dev = (VkDevice)(uintptr_t)a->x[0];
  const VkDeviceQueueInfo2 *info = (const VkDeviceQueueInfo2 *)(uintptr_t)a->x[1];
  VkQueue *out = (VkQueue *)(uintptr_t)a->x[2];
  PFN_vkGetDeviceQueue2 get = HOST(vkGetDeviceQueue2);
  if (get && info && out) {
    get(dev, info, out);
    note_queue(dev, info->queueFamilyIndex, *out);
  }
}

/* ---- memory -------------------------------------------------------------- */

/* A map of VK_WHOLE_SIZE needs the original allocation size. Group handles
 * by device within each bucket. Only the first page may be partially full.
 * Use 16 entries per page to amortize allocation across collisions. */
enum { MEM_SHARDS = 4, MEM_BUCKETS = 4, MEM_ITEMS = 16 };
struct mem_size {
  VkDeviceMemory mem;
  VkDeviceSize size;
};
struct mem_page {
  struct mem_page *next;
  VkDevice dev;
  unsigned count;
  struct mem_size items[MEM_ITEMS];
};
struct mem_shard {
  pthread_mutex_t mu;
  atomic_uint tags[MEM_BUCKETS];
  atomic_ushort hints[MEM_BUCKETS]; /* low byte: room, high byte: device present */
  struct mem_page *bucket[MEM_BUCKETS];
};
static struct mem_shard g_memory[MEM_SHARDS] = {
  { .mu = PTHREAD_MUTEX_INITIALIZER }, { .mu = PTHREAD_MUTEX_INITIALIZER },
  { .mu = PTHREAD_MUTEX_INITIALIZER }, { .mu = PTHREAD_MUTEX_INITIALIZER },
};

/* Fold five-bit groups into the 32 slots. Aligned handles then use
 * the bits above their common zero suffix, even at page alignment. */
static unsigned memory_hash(VkDeviceMemory mem)
{
  uint64_t x = (uintptr_t)mem;
  x ^= x >> 40;
  x ^= x >> 20;
  x ^= x >> 10;
  return (unsigned)(x ^ (x >> 5));
}

/* Handles are only unique within a device. Spread identical handles
 * across the shared overflow buckets as well as their tag counters. */
static unsigned overflow_hash(VkDevice dev, unsigned hash)
{
  return hash ^ memory_hash((VkDeviceMemory)(uintptr_t)dev);
}

/* Eight four-bit counters per bucket. Writers hold the shard lock.
 * Saturated counters are conservative until the bucket is small enough
 * to recount without walking a page chain. */
static unsigned memory_tag(unsigned hash)
{
  return 1u << (4 * (hash / (MEM_SHARDS * MEM_BUCKETS) % 8));
}

static void update_memory_tag(struct mem_shard *shard, unsigned bucket, unsigned tag, bool add)
{
  const struct mem_page *page = shard->bucket[bucket];
  unsigned value = atomic_load_explicit(&shard->tags[bucket], memory_order_relaxed);
  unsigned mask = 15u * tag;
  if (!page) {
    value = 0;
  } else if (add) {
    if ((value & mask) == mask) return;
    value += tag;
  } else {
    if ((value & mask) != mask) value -= tag;
    /* Any tag may have saturated while other devices held pages.
     * Recount once the entire bucket fits in 14 entries. */
    unsigned pairs = value & (value >> 1);
    if (!page->next && page->count < 15 && (pairs & (pairs >> 2) & 0x11111111u)) {
      value = 0;
      for (unsigned i = 0; i < page->count; ++i)
        value += memory_tag(overflow_hash(page->dev, memory_hash(page->items[i].mem)));
    }
  }
  atomic_store_explicit(&shard->tags[bucket], value, memory_order_relaxed);
}

static struct mem_page **memory_chain(struct mem_shard *shard, unsigned bucket, VkDevice dev)
{
  struct mem_page **link = &shard->bucket[bucket];
  while (*link && (*link)->dev != dev) link = &(*link)->next;
  return link;
}

/* A device sharing a bucket need not share its allocation hint. Hash
 * collisions only affect speculation. The page is checked under the lock. */
static unsigned device_bit(VkDevice dev)
{
  return 1u << (memory_hash((VkDeviceMemory)(uintptr_t)dev) % 8);
}

static void update_bucket(struct mem_shard *shard, unsigned bucket, const struct mem_page *head)
{
  unsigned hints = atomic_load_explicit(&shard->hints[bucket], memory_order_relaxed);
  if (!head->count) {
    /* Other devices can share the same bit. Only rebuild presence
     * when the remaining bucket can be checked without a traversal. */
    hints &= ~device_bit(head->dev);
    head = shard->bucket[bucket];
    if (!head || !head->next) hints = 0;
    else head = NULL; /* Keep conservative presence bits. */
  }
  if (head) {
    unsigned bit = device_bit(head->dev);
    hints |= bit << 8;
    if (head->count < MEM_ITEMS) hints |= bit;
    else hints &= ~bit;
  }
  atomic_store_explicit(&shard->hints[bucket], hints, memory_order_relaxed);
}

static bool remember_memory(VkDevice dev, VkDeviceMemory mem, VkDeviceSize size, unsigned hash)
{
  hash = overflow_hash(dev, hash);
  struct mem_shard *shard = &g_memory[hash % MEM_SHARDS];
  unsigned bucket = hash / MEM_SHARDS % MEM_BUCKETS;
  bool allocate = !(atomic_load_explicit(&shard->hints[bucket], memory_order_relaxed) & device_bit(dev));
  struct mem_page *spare;
  struct mem_page *page;
  for (;;) {
    spare = allocate ? malloc(sizeof *spare) : NULL;
    pthread_mutex_lock(&shard->mu);
    struct mem_page **link = memory_chain(shard, bucket, dev);
    page = *link;
    if (page && page->count < MEM_ITEMS) break;
    if (spare) {
      spare->dev = dev;
      spare->count = 0;
      spare->next = page;
      *link = page = spare;
      spare = NULL;
      break;
    }
    pthread_mutex_unlock(&shard->mu);
    if (allocate) return false;
    allocate = true;
  }
  page->items[page->count++] = (struct mem_size){mem, size};
  /* Interior inserts keep the same presence and free-space bits. */
  if (page->count == 1 || page->count == MEM_ITEMS || spare)
    update_bucket(shard, bucket, page);
  update_memory_tag(shard, bucket, memory_tag(hash), true);
  pthread_mutex_unlock(&shard->mu);
  if (spare) free(spare);
  return true;
}

/* An odd stride visits distinct slots in this power-of-two table.
 * Deletion can leave holes, so lookups must check all probes on a miss. */
static struct memory_slot *memory_candidate(struct memory_slot *slots, unsigned hash, unsigned probe)
{
  hash += probe * (2 * (hash / MEMORY_SLOTS) + 1);
  return &slots[hash % MEMORY_SLOTS];
}

/* The caller synchronizes allocation, map and free of the same handle.
 * Other handles only inspect the atomic key. Release/acquire transfers
 * ownership of the size field when a slot is reused. */
static bool track_allocation(VkDevice dev, VkDeviceMemory mem, const VkMemoryAllocateInfo *info)
{
  struct lvk_device *d = device_of(dev);
  if (d && !(d->types.visible & (1u << info->memoryTypeIndex))) return true;
  /* GPU-only devices never need these slots. Concurrent first allocations
   * publish one table, which stays alive until device destruction. */
  struct memory_slot *slots = d ? atomic_load_explicit(&d->memory, memory_order_acquire) : NULL;
  if (d && !slots) {
    struct memory_slot *fresh = calloc(MEMORY_SLOTS, sizeof *fresh);
    if (fresh) {
      if (atomic_compare_exchange_strong(&d->memory, &slots, fresh)) slots = fresh;
      else free(fresh);
    }
  }
  unsigned hash = memory_hash(mem);
  if (slots) {
    for (unsigned i = 0; i < MEMORY_PROBES; ++i) {
      struct memory_slot *slot = memory_candidate(slots, hash, i);
      VkDeviceMemory empty = VK_NULL_HANDLE;
      if (!atomic_load_explicit(&slot->mem, memory_order_relaxed) &&
          atomic_compare_exchange_strong_explicit(&slot->mem, &empty, mem,
                                                  memory_order_acquire, memory_order_relaxed)) {
        slot->size = info->allocationSize;
        return true;
      }
    }
  }
  return remember_memory(dev, mem, info->allocationSize, hash);
}

static VkDeviceSize memory_size(VkDevice dev, VkDeviceMemory mem, bool remove)
{
  if (!mem) return 0;
  unsigned hash = memory_hash(mem);
  struct lvk_device *d = device_of(dev);
  struct memory_slot *slots = d ? atomic_load_explicit(&d->memory, memory_order_acquire) : NULL;
  if (slots) {
    for (unsigned i = 0; i < MEMORY_PROBES; ++i) {
      struct memory_slot *slot = memory_candidate(slots, hash, i);
      if (atomic_load_explicit(&slot->mem, memory_order_relaxed) == mem) {
        VkDeviceSize size = slot->size;
        if (remove) atomic_store_explicit(&slot->mem, VK_NULL_HANDLE, memory_order_release);
        return size;
      }
    }
  }
  hash = overflow_hash(dev, hash);
  struct mem_shard *shard = &g_memory[hash % MEM_SHARDS];
  unsigned bucket = hash / MEM_SHARDS % MEM_BUCKETS;
  unsigned tags = atomic_load_explicit(&shard->tags[bucket], memory_order_relaxed);
  unsigned tag = memory_tag(hash);
  if (!(tags & (15u * tag)) ||
      !(atomic_load_explicit(&shard->hints[bucket], memory_order_relaxed) & (device_bit(dev) << 8))) return 0;
  pthread_mutex_lock(&shard->mu);
  struct mem_page **link = memory_chain(shard, bucket, dev);
  struct mem_page *head = *link;
  for (struct mem_page *p = head; p && p->dev == dev; p = p->next) {
    /* Check the most recently allocated handle first. */
    #pragma GCC unroll 4
    for (struct mem_size *it = p->items + p->count; it != p->items;) {
      --it;
      if (it->mem != mem) continue;
      VkDeviceSize size = it->size;
      if (remove) {
        *it = head->items[--head->count];
        if (!head->count) *link = head->next;
        /* Only a formerly full or now empty head changes the hint. */
        if (!head->count || head->count == MEM_ITEMS - 1)
          update_bucket(shard, bucket, head);
        update_memory_tag(shard, bucket, tag, false);
      }
      bool empty = !head->count;
      pthread_mutex_unlock(&shard->mu);
      if (empty) free(head);
      return size;
    }
  }
  pthread_mutex_unlock(&shard->mu);
  return 0;
}

static void h_allocate_memory(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkDevice dev = (VkDevice)(uintptr_t)a->x[0];
  const VkMemoryAllocateInfo *info = (const VkMemoryAllocateInfo *)(uintptr_t)a->x[1];
  VkDeviceMemory *out = (VkDeviceMemory *)(uintptr_t)a->x[3];
  PFN_vkAllocateMemory alloc = HOST(vkAllocateMemory);
  VkResult r = alloc ? alloc(dev, info, NULL, out) : VK_ERROR_INITIALIZATION_FAILED;
  if (r == VK_SUCCESS && !track_allocation(dev, *out, info)) {
    HOST(vkFreeMemory)(dev, *out, NULL);
    *out = VK_NULL_HANDLE;
    r = VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  a->ret = vk_ret(r);
}

static void h_free_memory(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkDevice dev = (VkDevice)(uintptr_t)a->x[0];
  VkDeviceMemory mem = (VkDeviceMemory)(uintptr_t)a->x[1];
  PFN_vkFreeMemory release = HOST(vkFreeMemory);
  if (!mem) return;
  memory_size(dev, mem, true);
  if (release) release(dev, mem, NULL);
}

static void declare_mapping(VkDevice dev, VkDeviceMemory mem, VkDeviceSize offset,
                            VkDeviceSize size, void *ptr)
{
  if (!ptr) return;
  if (size == VK_WHOLE_SIZE) {
    const VkDeviceSize total = memory_size(dev, mem, false);
    size = total > offset ? total - offset : 0;
  }
  if (size) arm64_exec_declare_host_range((uint64_t)(uintptr_t)ptr, size);
}

static void h_map_memory(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkDevice dev = (VkDevice)(uintptr_t)a->x[0];
  VkDeviceMemory mem = (VkDeviceMemory)(uintptr_t)a->x[1];
  void **pp = (void **)(uintptr_t)a->x[5];
  PFN_vkMapMemory map = HOST(vkMapMemory);
  const VkResult r = map && pp ? map(dev, mem, a->x[2], a->x[3],
                                     (VkMemoryMapFlags)a->x[4], pp)
                     : VK_ERROR_MEMORY_MAP_FAILED;
  if (r == VK_SUCCESS) declare_mapping(dev, mem, a->x[2], a->x[3], *pp);
  a->ret = vk_ret(r);
}

static void h_map_memory2(HostCallArgs *a, uintptr_t idx)
{
  VkDevice dev = (VkDevice)(uintptr_t)a->x[0];
  const VkMemoryMapInfo *info = (const VkMemoryMapInfo *)(uintptr_t)a->x[1];
  void **pp = (void **)(uintptr_t)a->x[2];
  PFN_vkMapMemory2 map = (PFN_vkMapMemory2)host_fn_at((int)idx);
  const VkResult r = map && info && pp ? map(dev, info, pp)
                     : VK_ERROR_MEMORY_MAP_FAILED;
  if (r == VK_SUCCESS)
    declare_mapping(dev, info->memory, info->offset, info->size, *pp);
  a->ret = vk_ret(r);
}

/* ---- debug callbacks ----------------------------------------------------- */

static _Atomic(uint64_t) g_fake_handle = 0x10000;

static void h_create_debug_object(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  /* (instance, pCreateInfo, pAllocator, pHandle): the callback is guest
   * code; the handle is ours and nothing is ever reported through it. */
  uint64_t *out = (uint64_t *)(uintptr_t)a->x[3];
  if (out) *out = atomic_fetch_add(&g_fake_handle, 1);
  a->ret = vk_ret(VK_SUCCESS);
}

static void h_nothing(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  a->ret = 0;
}

/* ---- surfaces ------------------------------------------------------------ */

struct lvk_surface { uint64_t window; };

static void h_create_android_surface(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  const VkAndroidSurfaceCreateInfoKHR *ci = (const void *)(uintptr_t)a->x[1];
  VkSurfaceKHR *out = (VkSurfaceKHR *)(uintptr_t)a->x[3];
  struct lvk_surface *surface = calloc(1, sizeof *surface);
  if (!surface) { a->ret = vk_ret(VK_ERROR_OUT_OF_HOST_MEMORY); return; }
  surface->window = (uint64_t)(uintptr_t)ci->window;
  arm_exec_native_window_ref(surface->window, 1);
  *out = (VkSurfaceKHR)(uintptr_t)surface;
  a->ret = vk_ret(VK_SUCCESS);
}

static void h_destroy_android_surface(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  struct lvk_surface *surface = (void *)(uintptr_t)a->x[1];
  if (surface) {
    arm_exec_native_window_ref(surface->window, -1);
    free(surface);
  }
  a->ret = 0;
}

static bool frame_size(VkSurfaceKHR handle, uint32_t *w, uint32_t *h)
{
  const struct lvk_surface *surface = (const void *)(uintptr_t)handle;
  int fw, fh;
  if (!surface || !arm_exec_native_window_size(surface->window, &fw, &fh)) return false;
  *w = (uint32_t)fw;
  *h = (uint32_t)fh;
  return true;
}

static bool fill_caps(VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR *c)
{
  uint32_t w, h;
  if (!frame_size(surface, &w, &h)) return false;
  memset(c, 0, sizeof *c);
  c->minImageCount = 2;
  c->maxImageCount = 4;
  c->currentExtent.width = w;
  c->currentExtent.height = h;
  c->minImageExtent.width = 1;
  c->minImageExtent.height = 1;
  c->maxImageExtent.width = w > 4096u ? w : 4096u;
  c->maxImageExtent.height = h > 4096u ? h : 4096u;
  c->maxImageArrayLayers = 1;
  c->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
  c->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
  c->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR |
                               VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
  c->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                           VK_IMAGE_USAGE_SAMPLED_BIT;
  return true;
}

static void h_surface_support(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkBool32 *out = (VkBool32 *)(uintptr_t)a->x[3];
  if (out)
    *out = family_has_graphics((VkPhysicalDevice)(uintptr_t)a->x[0],
                               (uint32_t)a->x[1]) ? VK_TRUE : VK_FALSE;
  a->ret = vk_ret(VK_SUCCESS);
}

static void h_surface_caps(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkSurfaceCapabilitiesKHR *c = (VkSurfaceCapabilitiesKHR *)(uintptr_t)a->x[2];
  a->ret = vk_ret(c && fill_caps((VkSurfaceKHR)(uintptr_t)a->x[1], c)
                   ? VK_SUCCESS : VK_ERROR_SURFACE_LOST_KHR);
}

static void h_surface_caps2(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  const VkPhysicalDeviceSurfaceInfo2KHR *info = (const void *)(uintptr_t)a->x[1];
  VkSurfaceCapabilities2KHR *c = (VkSurfaceCapabilities2KHR *)(uintptr_t)a->x[2];
  a->ret = vk_ret(c && info && fill_caps(info->surface, &c->surfaceCapabilities)
                   ? VK_SUCCESS : VK_ERROR_SURFACE_LOST_KHR);
}

/* Four-byte formats only: the present path reads pixels back as RGBA. */
static const VkSurfaceFormatKHR k_formats[] = {
  { VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
  { VK_FORMAT_R8G8B8A8_SRGB,  VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
};
#define NFORMATS (uint32_t)(sizeof k_formats / sizeof k_formats[0])

static void h_surface_formats(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  a->ret = vk_ret(fill_array((uint32_t *)(uintptr_t)a->x[2],
                             (void *)(uintptr_t)a->x[3], k_formats, NFORMATS,
                             sizeof k_formats[0]));
}

static void h_surface_formats2(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  uint32_t *count = (uint32_t *)(uintptr_t)a->x[2];
  VkSurfaceFormat2KHR *out = (VkSurfaceFormat2KHR *)(uintptr_t)a->x[3];
  if (!count) {
    a->ret = vk_ret(VK_ERROR_INITIALIZATION_FAILED);
    return;
  }
  if (!out) {
    *count = NFORMATS;
    a->ret = vk_ret(VK_SUCCESS);
    return;
  }
  const uint32_t k = *count < NFORMATS ? *count : NFORMATS;
  for (uint32_t i = 0; i < k; ++i) out[i].surfaceFormat = k_formats[i];
  *count = k;
  a->ret = vk_ret(k < NFORMATS ? VK_INCOMPLETE : VK_SUCCESS);
}

static const VkPresentModeKHR k_modes[] = {
  VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR,
};

static void h_present_modes(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  a->ret = vk_ret(fill_array((uint32_t *)(uintptr_t)a->x[2],
                             (void *)(uintptr_t)a->x[3], k_modes,
                             (uint32_t)(sizeof k_modes / sizeof k_modes[0]),
                             sizeof k_modes[0]));
}

static void h_group_present_modes(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkDeviceGroupPresentModeFlagsKHR *out =
    (VkDeviceGroupPresentModeFlagsKHR *)(uintptr_t)a->x[2];
  if (out) *out = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
  a->ret = vk_ret(VK_SUCCESS);
}

static void h_present_rects(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkRect2D r = { { 0, 0 }, { 0, 0 } };
  if (!frame_size((VkSurfaceKHR)(uintptr_t)a->x[1], &r.extent.width, &r.extent.height)) {
    a->ret = vk_ret(VK_ERROR_SURFACE_LOST_KHR);
    return;
  }
  a->ret = vk_ret(fill_array((uint32_t *)(uintptr_t)a->x[2],
                             (void *)(uintptr_t)a->x[3], &r, 1, sizeof r));
}

/* ---- swapchains ------------------------------------------------------------ */

#define MAX_IMAGES 4
_Static_assert(MAX_IMAGES <= UINT8_MAX, "swapchain index overflow");

/* One presented image on its way to the compositor. The guest owns it again,
 * and may acquire its image, when `pending` is clear. */
struct lvk_frame {
  VkBuffer buf;                       /* readback target               */
  VkDeviceMemory buf_mem;
  void *map;
  VkCommandBuffer cb;
  VkFence fence;
  bool signaled, borrowed, raw, display;
  atomic_bool pending;
};

struct lvk_swapchain {
  struct lvk_device *device;
  VkFormat format;
  VkExtent2D extent;
  uint32_t pool_family;
  uint8_t count, next;
  bool fifo;
  VkImage img[MAX_IMAGES];
  VkDeviceMemory mem[MAX_IMAGES];
  struct lvk_frame frame[MAX_IMAGES];
  VkCommandPool pool;
  /* The presenter shows submitted frames in order, so that a present returns
   * once its work is queued, as on a device. */
  pthread_t presenter;
  pthread_mutex_t mu;
  pthread_cond_t cv;                  /* a frame was queued or shown   */
  uint32_t order[MAX_IMAGES];
  unsigned queued, shown;
  bool presenting, stop;
  VkResult error;                     /* what the presenter ran into   */
};

static int memory_type(uint32_t compatible, uint32_t preferred)
{
  uint32_t best = compatible & preferred;
  return compatible ? __builtin_ctz(best ? best : compatible) : -1;
}

static void swapchain_free(struct lvk_swapchain *sc)
{
  if (!sc) return;
  VkDevice d = sc->device->dev;
  if (sc->presenting) {
    pthread_mutex_lock(&sc->mu);
    sc->stop = true;
    pthread_cond_broadcast(&sc->cv);
    pthread_mutex_unlock(&sc->mu);
    pthread_join(sc->presenter, NULL);
  }
  PFN_vkDestroyImage di = HOST(vkDestroyImage);
  PFN_vkFreeMemory fm = HOST(vkFreeMemory);
  if (sc->pool) HOST(vkDestroyCommandPool)(d, sc->pool, NULL);
  for (uint32_t i = 0; i < sc->count; ++i) {
    if (sc->img[i]) di(d, sc->img[i], NULL);
    if (sc->mem[i]) fm(d, sc->mem[i], NULL);
    struct lvk_frame *f = &sc->frame[i];
    if (f->map) {
      if (f->borrowed) luna_comp_reclaim_mapping(f->map);
      HOST(vkUnmapMemory)(d, f->buf_mem);
    }
    if (f->buf) HOST(vkDestroyBuffer)(d, f->buf, NULL);
    if (f->buf_mem) fm(d, f->buf_mem, NULL);
    if (f->fence) HOST(vkDestroyFence)(d, f->fence, NULL);
  }
  pthread_cond_destroy(&sc->cv);
  pthread_mutex_destroy(&sc->mu);
  free(sc);
}

static VkResult swapchain_make(struct lvk_swapchain *sc,
                               const VkSwapchainCreateInfoKHR *ci)
{
  VkDevice d = sc->device->dev;
  PFN_vkCreateImage ci_ = HOST(vkCreateImage);
  PFN_vkGetImageMemoryRequirements imr = HOST(vkGetImageMemoryRequirements);
  PFN_vkAllocateMemory am = HOST(vkAllocateMemory);
  PFN_vkBindImageMemory bim = HOST(vkBindImageMemory);
  if (!sc->device->pd || !ci_ || !imr || !am || !bim)
    return VK_ERROR_INITIALIZATION_FAILED;

  VkImageCreateInfo ic = {
    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
    .imageType = VK_IMAGE_TYPE_2D,
    .format = sc->format,
    .extent = { sc->extent.width, sc->extent.height, 1 },
    .mipLevels = 1,
    .arrayLayers = ci->imageArrayLayers ? ci->imageArrayLayers : 1,
    .samples = VK_SAMPLE_COUNT_1_BIT,
    .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = ci->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
    .sharingMode = ci->imageSharingMode,
    .queueFamilyIndexCount = ci->queueFamilyIndexCount,
    .pQueueFamilyIndices = ci->pQueueFamilyIndices,
    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
  };
  for (uint32_t i = 0; i < sc->count; ++i) {
    VkResult r = ci_(d, &ic, NULL, &sc->img[i]);
    if (r != VK_SUCCESS) return r;
    VkMemoryRequirements req;
    imr(d, sc->img[i], &req);
    int type = memory_type(req.memoryTypeBits, sc->device->types.local);
    if (type < 0) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkMemoryAllocateInfo ai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size,
      .memoryTypeIndex = (uint32_t)type,
    };
    if ((r = am(d, &ai, NULL, &sc->mem[i])) != VK_SUCCESS) return r;
    if ((r = bim(d, sc->img[i], sc->mem[i], 0)) != VK_SUCCESS) return r;
  }

  return VK_SUCCESS;
}

static void h_create_swapchain(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkDevice dev = (VkDevice)(uintptr_t)a->x[0];
  const VkSwapchainCreateInfoKHR *ci =
    (const VkSwapchainCreateInfoKHR *)(uintptr_t)a->x[1];
  VkSwapchainKHR *out = (VkSwapchainKHR *)(uintptr_t)a->x[3];
  struct lvk_swapchain *sc = ci && out ? calloc(1, sizeof *sc) : NULL;
  if (!sc) {
    a->ret = vk_ret(VK_ERROR_OUT_OF_HOST_MEMORY);
    return;
  }
  sc->device = dev ? device_of(dev) : NULL;
  if (!sc->device) {
    free(sc);
    a->ret = vk_ret(VK_ERROR_INITIALIZATION_FAILED);
    return;
  }
  pthread_mutex_init(&sc->mu, NULL);
  pthread_cond_init(&sc->cv, NULL);
  sc->format = ci->imageFormat;
  sc->extent = ci->imageExtent;
  sc->count = ci->minImageCount < 2 ? 2
              : ci->minImageCount > MAX_IMAGES ? MAX_IMAGES : ci->minImageCount;
  sc->fifo = ci->presentMode == VK_PRESENT_MODE_FIFO_KHR ||
             ci->presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR;
  sc->pool_family = UINT32_MAX;
  const VkResult r = swapchain_make(sc, ci);
  fprintf(stderr, "[vulkan] swapchain %ux%u format=%d images=%u -> %d\n",
          sc->extent.width, sc->extent.height, (int)sc->format, sc->count,
          (int)r);
  if (r != VK_SUCCESS) {
    swapchain_free(sc);
    a->ret = vk_ret(r);
    return;
  }
  *out = (VkSwapchainKHR)(uintptr_t)sc;
  a->ret = vk_ret(VK_SUCCESS);
}

static void h_destroy_swapchain(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  swapchain_free((struct lvk_swapchain *)(uintptr_t)a->x[1]);
}

static void h_get_swapchain_images(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  struct lvk_swapchain *sc = (struct lvk_swapchain *)(uintptr_t)a->x[1];
  if (!sc) {
    a->ret = vk_ret(VK_ERROR_SURFACE_LOST_KHR);
    return;
  }
  a->ret = vk_ret(fill_array((uint32_t *)(uintptr_t)a->x[2],
                             (void *)(uintptr_t)a->x[3], sc->img, sc->count,
                             sizeof sc->img[0]));
}

static VkResult signal_image(struct lvk_device *device, VkSemaphore sem, VkFence fence)
{
  struct lvk_queue *q = atomic_load(&device->graphics);
  if (!q) return VK_ERROR_DEVICE_LOST;
  PFN_vkQueueSubmit submit = HOST(vkQueueSubmit);
  if (!submit) return VK_ERROR_DEVICE_LOST;
  /* A fence alone can follow the queue without an empty batch. */
  if (!sem) return queue_submit(q->handle, &q->mu, submit, 0, NULL, fence);
  VkSubmitInfo si = {
    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
    .signalSemaphoreCount = 1, .pSignalSemaphores = &sem,
  };
  return queue_submit(q->handle, &q->mu, submit, 1, &si, fence);
}

/* A wait that found nothing ready. Returns how long it may still last, 0 when
 * its time is up. A guest thread that can park leaves its engine to others
 * and repeats the call; the pauses grow with the wait, so that they stay a
 * small part of it. */
static uint64_t wait_left(HostCallArgs *a, uint64_t timeout)
{
  const uint64_t now = luna_os_monotonic_ns();
  if (!a->since_ns) a->since_ns = now;
  const uint64_t waited = now - a->since_ns;
  if (waited >= timeout) return 0;
  const uint64_t left = timeout - waited;
  if (a->can_park) {
    uint64_t pause = waited / 8;
    if (pause < 50000) pause = 50000;
    if (pause > 1000000) pause = 1000000;
    a->park_ns = pause < left ? pause : left;
  }
  return left;
}

/* vkWaitForFences, vkWaitSemaphores: the timeout is the last argument. */
static void h_wait(HostCallArgs *a, uintptr_t idx)
{
  uint64_t *arg = &a->x[idx == LVK_vkWaitForFences ? 4 : 2];
  const uint64_t timeout = *arg;
  *arg = 0;
  vk_generic(a, idx);
  if ((VkResult)a->ret != VK_TIMEOUT) return;
  const uint64_t left = wait_left(a, timeout);
  if (!left || a->park_ns) return;
  *arg = left;
  vk_generic(a, idx);
}

/* Wait until the presenter is done with a frame. */
static void frame_wait(struct lvk_swapchain *sc, struct lvk_frame *f)
{
  if (!atomic_load_explicit(&f->pending, memory_order_acquire)) return;
  pthread_mutex_lock(&sc->mu);
  while (atomic_load_explicit(&f->pending, memory_order_relaxed)) pthread_cond_wait(&sc->cv, &sc->mu);
  pthread_mutex_unlock(&sc->mu);
}

/* An image is free once its last present was copied. Commit the image index
 * only after signaling succeeds so a failed acquire leaves the same image
 * available for retry. */
static VkResult acquire(HostCallArgs *a, struct lvk_swapchain *sc, uint64_t timeout,
                        VkSemaphore sem, VkFence fence, uint32_t *index)
{
  if (!sc || !index) return VK_ERROR_SURFACE_LOST_KHR;
  struct lvk_frame *f = &sc->frame[sc->next];
  if (atomic_load_explicit(&f->pending, memory_order_acquire)) {
    if (!timeout) return VK_NOT_READY;
    for (;;) {
      const uint64_t left = wait_left(a, timeout);
      if (!left) return VK_TIMEOUT;
      if (a->park_ns) return VK_TIMEOUT;
      if (left > UINT32_MAX) {
        frame_wait(sc, f);
        break;
      }
      const struct timespec step = { .tv_nsec = left < 1000000 ? (long)left : 1000000 };
      nanosleep(&step, NULL);
      if (!atomic_load_explicit(&f->pending, memory_order_acquire)) break;
    }
  }
  if (sem || fence) {
    VkResult r = signal_image(sc->device, sem, fence);
    if (r != VK_SUCCESS) return r;
  }
  *index = sc->next;
  if (++sc->next == sc->count) sc->next = 0;
  return VK_SUCCESS;
}

static void h_acquire_next_image(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  a->ret = vk_ret(acquire(a, (struct lvk_swapchain *)(uintptr_t)a->x[1], a->x[2],
                          (VkSemaphore)(uintptr_t)a->x[3], (VkFence)(uintptr_t)a->x[4],
                          (uint32_t *)(uintptr_t)a->x[5]));
}

static void h_acquire_next_image2(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  const VkAcquireNextImageInfoKHR *info =
    (const VkAcquireNextImageInfoKHR *)(uintptr_t)a->x[1];
  if (!info) {
    a->ret = vk_ret(VK_ERROR_INITIALIZATION_FAILED);
    return;
  }
  a->ret = vk_ret(acquire(a, (struct lvk_swapchain *)(uintptr_t)info->swapchain, info->timeout,
                          info->semaphore, info->fence,
                          (uint32_t *)(uintptr_t)a->x[2]));
}

/* Hidden swapchains do not need a transfer buffer. Keep a successful
 * binding for retries even if the first map fails. */
static VkResult map_readback(struct lvk_swapchain *sc, struct lvk_frame *f)
{
  VkDevice dev = sc->device->dev;
  PFN_vkMapMemory map = HOST(vkMapMemory);
  if (!map) return VK_ERROR_INITIALIZATION_FAILED;
  if (!f->buf_mem) {
    PFN_vkCreateBuffer create = HOST(vkCreateBuffer);
    PFN_vkGetBufferMemoryRequirements requirements = HOST(vkGetBufferMemoryRequirements);
    PFN_vkBindBufferMemory bind = HOST(vkBindBufferMemory);
    if (!create || !requirements || !bind) return VK_ERROR_INITIALIZATION_FAILED;
    if (!f->buf) {
      VkBufferCreateInfo bc = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)sc->extent.width * sc->extent.height * 4u,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      };
      VkBuffer buf;
      VkResult r = create(dev, &bc, NULL, &buf);
      if (r != VK_SUCCESS) return r;
      f->buf = buf;
    }
    VkMemoryRequirements req;
    requirements(dev, f->buf, &req);
    const struct memory_types *types = &sc->device->types;
    int type = memory_type(req.memoryTypeBits & types->readback, types->cached);
    if (type < 0) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkMemoryAllocateInfo ai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size, .memoryTypeIndex = (uint32_t)type,
    };
    VkDeviceMemory mem;
    VkResult r = HOST(vkAllocateMemory)(dev, &ai, NULL, &mem);
    if (r != VK_SUCCESS) return r;
    r = bind(dev, f->buf, mem, 0);
    if (r != VK_SUCCESS) {
      HOST(vkFreeMemory)(dev, mem, NULL);
      return r;
    }
    f->buf_mem = mem;
  }
  void *pixels;
  VkResult r = map(dev, f->buf_mem, 0, VK_WHOLE_SIZE, 0, &pixels);
  if (r == VK_SUCCESS) f->map = pixels;
  return r;
}

/* The copy of one swapchain image into the readback buffer, recorded once
 * per image and resubmitted on every present. */
static VkResult readback_commands(struct lvk_swapchain *sc, uint32_t i,
                                  uint32_t family)
{
  VkDevice d = sc->device->dev;
  struct lvk_frame *f = &sc->frame[i];
  if (sc->pool && sc->pool_family != family) {
    for (uint32_t k = 0; k < sc->count; ++k) {
      frame_wait(sc, &sc->frame[k]);
      sc->frame[k].cb = NULL;
    }
    HOST(vkDestroyCommandPool)(d, sc->pool, NULL);
    sc->pool = VK_NULL_HANDLE;
  }
  if (!sc->pool) {
    VkCommandPoolCreateInfo pc = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .queueFamilyIndex = family,
    };
    VkResult r = HOST(vkCreateCommandPool)(d, &pc, NULL, &sc->pool);
    if (r != VK_SUCCESS) return r;
    sc->pool_family = family;
  }
  if (f->cb) return VK_SUCCESS;

  /* Publish only fully recorded buffers. Unused images cost no commands. */
  VkCommandBufferAllocateInfo ai = {
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
    .commandPool = sc->pool,
    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
    .commandBufferCount = 1,
  };
  VkCommandBuffer cb;
  VkResult r = HOST(vkAllocateCommandBuffers)(d, &ai, &cb);
  if (r != VK_SUCCESS) return r;
  if (!f->map && (r = map_readback(sc, f)) != VK_SUCCESS) goto fail;
  VkCommandBufferBeginInfo bi = {
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
  };
  r = HOST(vkBeginCommandBuffer)(cb, &bi);
  if (r != VK_SUCCESS) goto fail;
  const VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
  VkImageMemoryBarrier to_src = {
    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT |
    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
    .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
    .image = sc->img[i],
    .subresourceRange = range,
  };
  HOST(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
                             NULL, 1, &to_src);
  VkBufferImageCopy copy = {
    .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    .imageExtent = { sc->extent.width, sc->extent.height, 1 },
  };
  HOST(vkCmdCopyImageToBuffer)(cb, sc->img[i],
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f->buf,
                               1, &copy);
  VkImageMemoryBarrier back = to_src;
  back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  back.dstAccessMask = 0;
  back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  back.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  VkBufferMemoryBarrier to_host = {
    .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
    .buffer = f->buf,
    .size = VK_WHOLE_SIZE,
  };
  HOST(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT |
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, NULL, 1, &to_host, 1, &back);
  r = HOST(vkEndCommandBuffer)(cb);
  if (r != VK_SUCCESS) goto fail;
  f->cb = cb;
  return VK_SUCCESS;
fail:
  HOST(vkFreeCommandBuffers)(d, sc->pool, 1, &cb);
  return r;
}

/* Only submission needs queue exclusion. Never hold it while waiting for
 * the readback fence or handing pixels to the compositor. */
static VkResult submit_readback(VkQueue q, pthread_mutex_t *mu, PFN_vkQueueSubmit submit,
                                const VkCommandBuffer *cb, VkFence fence,
                                uint32_t count, const VkSemaphore *semaphores)
{
  /* The stage mask is identical for every semaphore on every queue. */
  enum { ALL = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT };
  static const VkPipelineStageFlags common[] = {
    ALL, ALL, ALL, ALL, ALL, ALL, ALL, ALL,
    ALL, ALL, ALL, ALL, ALL, ALL, ALL, ALL,
  };
  VkPipelineStageFlags *extra = NULL;
  if (count > sizeof common / sizeof *common) {
    extra = calloc(count, sizeof *extra);
    if (!extra) return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t k = 0; k < count; ++k) extra[k] = ALL;
  }
  VkSubmitInfo si = {
    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
    .commandBufferCount = cb ? 1 : 0, .pCommandBuffers = cb,
    .waitSemaphoreCount = count, .pWaitSemaphores = semaphores, .pWaitDstStageMask = extra ? extra : common,
  };
  VkResult result = queue_submit(q, mu, submit, 1, &si, fence);
  if (extra) free(extra);
  return result;
}

/* A semaphore-only present uses the fence but never borrows the mapping. */
static VkResult prepare_fence(VkDevice dev, struct lvk_frame *f)
{
  if (!f->fence) {
    PFN_vkCreateFence create = HOST(vkCreateFence);
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    VkFenceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence;
    VkResult r = create(dev, &info, NULL, &fence);
    if (r == VK_SUCCESS) f->fence = fence;
    return r;
  }
  if (!f->signaled) return VK_SUCCESS;
  VkResult r = HOST(vkResetFences)(dev, 1, &f->fence);
  if (r == VK_SUCCESS) f->signaled = false;
  return r;
}

/* Hand a finished copy to whoever shows it. */
static void show_frame(struct lvk_swapchain *sc, struct lvk_frame *f)
{
  static atomic_uint presented;
  const int w = (int)sc->extent.width, h = (int)sc->extent.height;
  if (g_trace_frames || !atomic_load_explicit(&presented, memory_order_relaxed)) {
    unsigned n = atomic_fetch_add_explicit(&presented, 1, memory_order_relaxed) + 1;
    if (n == 1 || (g_trace_frames && n % 60 == 0))
      fprintf(stderr, "[vulkan] vkQueuePresentKHR #%u %dx%d\n", n, w, h);
  }
  bool bgra = sc->format == VK_FORMAT_B8G8R8A8_UNORM || sc->format == VK_FORMAT_B8G8R8A8_SRGB;
  if (f->raw) luna_qfkey_publish(f->map, w, h, w * 4, bgra);
  if (f->display && sc->fifo) {
    luna_comp_submit_mapping(w, h, f->map, bgra);
    f->borrowed = true;
  } else if (f->display) {
    luna_comp_submit_pixels(w, h, f->map, w * 4, bgra, 0);
  }
}

static void *presenter_main(void *arg)
{
  struct lvk_swapchain *sc = arg;
  luna_os_thread_name("vk-present");
  pthread_mutex_lock(&sc->mu);
  for (;;) {
    while (sc->shown == sc->queued && !sc->stop) pthread_cond_wait(&sc->cv, &sc->mu);
    if (sc->shown == sc->queued) break;
    struct lvk_frame *f = &sc->frame[sc->order[sc->shown % MAX_IMAGES]];
    pthread_mutex_unlock(&sc->mu);
    VkResult r = HOST(vkWaitForFences)(sc->device->dev, 1, &f->fence, VK_TRUE, UINT64_MAX);
    if (r == VK_SUCCESS) {
      f->signaled = true;
      if (f->raw || f->display) show_frame(sc, f);
    }
    pthread_mutex_lock(&sc->mu);
    if (r != VK_SUCCESS) sc->error = r;
    ++sc->shown;
    atomic_store_explicit(&f->pending, false, memory_order_release);
    pthread_cond_broadcast(&sc->cv);
  }
  pthread_mutex_unlock(&sc->mu);
  return NULL;
}

static VkResult present_image(VkQueue q, struct lvk_swapchain *sc, uint32_t i,
                              uint32_t count, const VkSemaphore *semaphores)
{
  if (!sc || i >= sc->count) return VK_ERROR_SURFACE_LOST_KHR;
  struct lvk_frame *f = &sc->frame[i];
  frame_wait(sc, f);   /* an acquired image never waits here */
  int w = (int)sc->extent.width, h = (int)sc->extent.height;
  bool display = luna_comp_active();
  bool raw = !display || !luna_comp_captures_qfkey();
  if (raw) {
    luna_qfkey_start("lunaria", w, h);
    raw = luna_qfkey_wants_frame() && luna_qfkey_frame_fits(w, h);
  }
  /* No consumer needs pixels. Still consume guest wait semaphores once. */
  bool readback = display || raw;
  if (!readback && !count) return VK_SUCCESS;

  struct lvk_queue *queue = device_queue(sc->device, q);
  if (readback) {
    VkResult r = readback_commands(sc, i, queue ? queue->family : 0);
    if (r != VK_SUCCESS) return r;
  }
  VkResult r = prepare_fence(sc->device->dev, f);
  if (r != VK_SUCCESS) return r;
  if (!sc->presenting) {
    if (pthread_create(&sc->presenter, NULL, presenter_main, sc)) return VK_ERROR_OUT_OF_HOST_MEMORY;
    sc->presenting = true;
  }
  if (readback && f->borrowed) {
    luna_comp_reclaim_mapping(f->map);
    f->borrowed = false;
  }
  r = submit_readback(q, queue ? &queue->mu : &g_untracked_mu, HOST(vkQueueSubmit),
                      readback ? &f->cb : NULL, f->fence, count, semaphores);
  if (r != VK_SUCCESS) return r;
  f->raw = raw;
  f->display = display;
  pthread_mutex_lock(&sc->mu);
  atomic_store_explicit(&f->pending, true, memory_order_relaxed);
  sc->order[sc->queued++ % MAX_IMAGES] = i;
  r = sc->error;
  sc->error = VK_SUCCESS;
  pthread_cond_broadcast(&sc->cv);
  pthread_mutex_unlock(&sc->mu);
  return r;
}

static void h_queue_present(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  VkQueue q = (VkQueue)(uintptr_t)a->x[0];
  const VkPresentInfoKHR *pi = (const VkPresentInfoKHR *)(uintptr_t)a->x[1];
  if (!pi) {
    a->ret = vk_ret(VK_ERROR_INITIALIZATION_FAILED);
    return;
  }
  VkResult result = VK_SUCCESS;
  for (uint32_t s = 0; s < pi->swapchainCount; ++s) {
    struct lvk_swapchain *sc = (struct lvk_swapchain *)(uintptr_t)pi->pSwapchains[s];
    VkResult r = present_image(q, sc, pi->pImageIndices[s],
                               s == 0 ? pi->waitSemaphoreCount : 0, pi->pWaitSemaphores);
    if (pi->pResults) pi->pResults[s] = r;
    if (r != VK_SUCCESS && result == VK_SUCCESS) result = r;
  }
  a->ret = vk_ret(result);
}

static void h_swapchain_status(HostCallArgs *a, uintptr_t idx)
{
  (void)idx;
  a->ret = vk_ret(VK_SUCCESS);
}

static float lvk_float_arg(const HostCallArgs *a, unsigned i)
{
  uint32_t bits = (uint32_t)a->v[i];
  float value;
  memcpy(&value, &bits, sizeof value);
  return value;
}

static void h_cmd_set_depth_bias(HostCallArgs *a, uintptr_t idx)
{
  PFN_vkCmdSetDepthBias fn = (PFN_vkCmdSetDepthBias)host_fn_at((int)idx);
  if (fn)
    fn((VkCommandBuffer)(uintptr_t)a->x[0],
       lvk_float_arg(a, 0), lvk_float_arg(a, 1), lvk_float_arg(a, 2));
}

static void h_cmd_set_depth_bounds(HostCallArgs *a, uintptr_t idx)
{
  PFN_vkCmdSetDepthBounds fn = (PFN_vkCmdSetDepthBounds)host_fn_at((int)idx);
  if (fn)
    fn((VkCommandBuffer)(uintptr_t)a->x[0],
       lvk_float_arg(a, 0), lvk_float_arg(a, 1));
}

static void h_cmd_set_extra_primitive_overestimation_size_ext(HostCallArgs *a, uintptr_t idx)
{
  typedef void (VKAPI_PTR *PFN_fn)(VkCommandBuffer, float);
  PFN_fn fn = (PFN_fn)host_fn_at((int)idx);
  if (fn) fn((VkCommandBuffer)(uintptr_t)a->x[0], lvk_float_arg(a, 0));
}

static void h_cmd_set_line_width(HostCallArgs *a, uintptr_t idx)
{
  PFN_vkCmdSetLineWidth fn = (PFN_vkCmdSetLineWidth)host_fn_at((int)idx);
  if (fn) fn((VkCommandBuffer)(uintptr_t)a->x[0], lvk_float_arg(a, 0));
}

static void h_set_device_memory_priority_ext(HostCallArgs *a, uintptr_t idx)
{
  typedef void (VKAPI_PTR *PFN_fn)(VkDevice, VkDeviceMemory, float);
  PFN_fn fn = (PFN_fn)host_fn_at((int)idx);
  if (fn)
    fn((VkDevice)(uintptr_t)a->x[0], (VkDeviceMemory)(uintptr_t)a->x[1],
       lvk_float_arg(a, 0));
}

/* ---- setup ----------------------------------------------------------------- */

static const struct vk_handler k_handlers[] = {
  { .fn = vk_generic },
  { LVK_vkCmdSetDepthBias, h_cmd_set_depth_bias },
  { LVK_vkCmdSetDepthBounds, h_cmd_set_depth_bounds },
  { LVK_vkCmdSetExtraPrimitiveOverestimationSizeEXT, h_cmd_set_extra_primitive_overestimation_size_ext },
  { LVK_vkCmdSetLineWidth, h_cmd_set_line_width },
  { LVK_vkSetDeviceMemoryPriorityEXT, h_set_device_memory_priority_ext },
  { LVK_vkGetInstanceProcAddr, h_get_instance_proc_addr },
  { LVK_vkGetDeviceProcAddr, h_get_device_proc_addr },
  { LVK_vkEnumerateInstanceExtensionProperties, h_enum_instance_ext },
  { LVK_vkEnumerateInstanceLayerProperties, h_enum_instance_layers },
  { LVK_vkEnumerateDeviceExtensionProperties, h_enum_device_ext },
  { LVK_vkEnumerateDeviceLayerProperties, h_enum_device_layers },
  { LVK_vkCreateInstance, h_create_instance },
  { LVK_vkDestroyInstance, h_destroy_instance },
  { LVK_vkCreateDevice, h_create_device },
  { LVK_vkDestroyDevice, h_destroy_device },
  { LVK_vkDeviceWaitIdle, h_device_wait_idle },
  { LVK_vkWaitForFences, h_wait },
  { LVK_vkWaitSemaphores, h_wait },
  { LVK_vkWaitSemaphoresKHR, h_wait },
  { LVK_vkQueueSubmit, h_queue_call },
  { LVK_vkQueueSubmit2, h_queue_call },
  { LVK_vkQueueSubmit2KHR, h_queue_call },
  { LVK_vkQueueWaitIdle, h_queue_call },
  { LVK_vkQueueBindSparse, h_queue_call },
  { LVK_vkGetDeviceQueue, h_get_device_queue },
  { LVK_vkGetDeviceQueue2, h_get_device_queue2 },
  { LVK_vkAllocateMemory, h_allocate_memory },
  { LVK_vkFreeMemory, h_free_memory },
  { LVK_vkMapMemory, h_map_memory },
  { LVK_vkMapMemory2, h_map_memory2 },
  { LVK_vkMapMemory2KHR, h_map_memory2 },
  { LVK_vkCreateDebugUtilsMessengerEXT, h_create_debug_object },
  { LVK_vkDestroyDebugUtilsMessengerEXT, h_nothing },
  { LVK_vkSubmitDebugUtilsMessageEXT, h_nothing },
  { LVK_vkCreateDebugReportCallbackEXT, h_create_debug_object },
  { LVK_vkDestroyDebugReportCallbackEXT, h_nothing },
  { LVK_vkDebugReportMessageEXT, h_nothing },
  { LVK_vkCreateAndroidSurfaceKHR, h_create_android_surface },
  { LVK_vkDestroySurfaceKHR, h_destroy_android_surface },
  { LVK_vkGetPhysicalDeviceSurfaceSupportKHR, h_surface_support },
  { LVK_vkGetPhysicalDeviceSurfaceCapabilitiesKHR, h_surface_caps },
  { LVK_vkGetPhysicalDeviceSurfaceCapabilities2KHR, h_surface_caps2 },
  { LVK_vkGetPhysicalDeviceSurfaceFormatsKHR, h_surface_formats },
  { LVK_vkGetPhysicalDeviceSurfaceFormats2KHR, h_surface_formats2 },
  { LVK_vkGetPhysicalDeviceSurfacePresentModesKHR, h_present_modes },
  { LVK_vkGetDeviceGroupSurfacePresentModesKHR, h_group_present_modes },
  { LVK_vkGetPhysicalDevicePresentRectanglesKHR, h_present_rects },
  { LVK_vkCreateSwapchainKHR, h_create_swapchain },
  { LVK_vkDestroySwapchainKHR, h_destroy_swapchain },
  { LVK_vkGetSwapchainImagesKHR, h_get_swapchain_images },
  { LVK_vkAcquireNextImageKHR, h_acquire_next_image },
  { LVK_vkAcquireNextImage2KHR, h_acquire_next_image2 },
  { LVK_vkQueuePresentKHR, h_queue_present },
  { LVK_vkGetSwapchainStatusKHR, h_swapchain_status },
};

static void vk_init(void)
{
  const char *e = getenv("LUNARIA_VULKAN");
  if (e && e[0] == '0') return;
  if (!LVK_ABI_OK) {
    fprintf(stderr, "[vulkan] this host's calling convention is not "
                    "supported; Vulkan stays off\n");
    return;
  }
  /* Android GPUs sample ASTC and ETC2, and apps ship only those. Mesa's
   * drivers decode them in a compute shader when asked to. */
  luna_os_setenv("vk_require_astc", "true", 0);
  luna_os_setenv("vk_require_etc2", "true", 0);
#ifdef _WIN32
  g_lib = luna_os_library_open_local("vulkan-1.dll");
#elif defined(__APPLE__)
  g_lib = luna_os_library_open_local("libMoltenVK.dylib");
#else
  g_lib = luna_os_library_open_local("libvulkan.so.1");
  if (!g_lib) g_lib = luna_os_library_open_local("libvulkan.so");
#endif
  if (!g_lib) {
    fprintf(stderr, "[vulkan] no host libvulkan (%s); Vulkan stays off\n",
            luna_os_library_error());
    return;
  }
  g_gipa = (PFN_vkGetInstanceProcAddr)lib_fn("vkGetInstanceProcAddr");
  if (!g_gipa) {
    fprintf(stderr, "[vulkan] host libvulkan has no vkGetInstanceProcAddr\n");
    return;
  }
  enum { HANDLERS = sizeof k_handlers / sizeof k_handlers[0] };
  _Static_assert(HANDLERS <= UINT8_MAX + 1, "Vulkan handler index overflow");
  const char *trace = getenv("LUNARIA_TRACE_VK");
  const char *skip = getenv("LUNARIA_TRACE_VK_SKIP");
  g_trace_frames = trace != NULL;
  g_trace_calls = trace && atoi(trace) >= 2;
  g_trace_skip = skip ? (unsigned)strtoul(skip, NULL, 0) : 0;
  g_handlers = k_handlers;
  for (size_t i = 1; i < HANDLERS; ++i)
    g_handler_index[k_handlers[i].command] = (uint8_t)i;
  g_ok = true;
  fprintf(stderr, "[vulkan] bridging to the host's libvulkan (%u commands)\n",
          (unsigned)NCMD);
}

bool luna_vk_available(void)
{
  pthread_once(&g_once, vk_init);
  return g_ok;
}

uint64_t luna_vk_symbol(const char *name)
{
  pthread_once(&g_once, vk_init);
  if (!g_ok || !name || strncmp(name, "vk", 2) != 0) return 0;
  const int i = cmd_index(name);
  if (i < 0) return 0;
  /* dlsym() on libvulkan.so: what the host loader exports, plus the
   * Android entry points emulated here. */
  if (needs_host_symbol(i) && !luna_os_library_symbol(g_lib, name)) return 0;
  return tramp_at(i);
}

/* luna_vm.h — the state one Android VM owns.
 *
 * A VM's state belongs here, not in file-scope variables, so that a second VM (a service host forked from the
 * zygote, or one day a second VM in the same process) never shares it by accident.  Today a process runs exactly
 * one VM, reached as `luna_vm`; code names the field (`luna_vm.activity_depth`) rather than a bare global, which
 * is what lets a later change make `luna_vm` a per-thread or per-context pointer without touching the callers.
 *
 * Moving a global in: add the field here, initialise it in the definition of `luna_vm` (loader.c) if zero is not
 * right, and replace the name.  What is process-wide on purpose (signal-handler flags, the zygote client socket,
 * guest-visible host libraries) stays out. */
#ifndef LUNA_VM_H
#define LUNA_VM_H
#include <stddef.h>
/* One slot per module whose state moved out of file-scope variables.  A module keeps its state in a struct of its
 * own (private to its .c file, so it may use that file's types) and reaches it through luna_vm_module(). */
enum luna_vm_module_id {
  LUNA_VM_ARM, LUNA_VM_LINKER64, LUNA_VM_APK, LUNA_VM_DVM, LUNA_VM_DVM_JNI, LUNA_VM_DVM_SQLITE, LUNA_VM_JVM, LUNA_VM_JVM_FIELDS,
  LUNA_VM_DVM_RT0, LUNA_VM_DVM_RT1, LUNA_VM_DVM_RT2, LUNA_VM_DVM_RT3, LUNA_VM_DVM_RT4, LUNA_VM_DVM_RT5, LUNA_VM_DVM_RT6, LUNA_VM_DVM_RT7, LUNA_VM_DVM_RT8, LUNA_VM_DVM_RT9,
  LUNA_VM_ARMX_BASE, LUNA_VM_ARMX_END = LUNA_VM_ARMX_BASE + 1024,   /* arm_exec.cpp: one per variable */
  LUNA_VM_MODULES
};

#ifdef __cplusplus
/* arm_exec.cpp reaches its slots through this (the rest of the header is C: _Atomic, the weak definition). */
extern "C" void *luna_vm_module_ext(int id, size_t size, void (*init)(void *));
#else
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "jvm/jvm.h"

struct activity_command;
struct luna_process_pool;

struct luna_vm {
  struct jvm launch_jvm;                 /* the JVM the launched APK or ELF runs on */
  struct luna_process_pool *component_pool;   /* this VM's own secondary processes */
  int dump_arm64;                        /* stall dump reports the A64 JIT instead of the A32 one */

  /* Activity manager: commands queued by Binder, the back stack and what is visible. */
  pthread_mutex_t activity_lock;
  struct activity_command *activity_head, *activity_tail, *activity_current;
  unsigned activity_queued;
  uint32_t activity_serial, activity_stack[32];
  int activity_depth;
  atomic_uint activity_focused;
  uint32_t activity_closed[32];
  unsigned activity_nclosed;
  uint32_t activity_visible[32];
  unsigned activity_nvisible;

  _Atomic(void *) module[LUNA_VM_MODULES];
};

/* On ELF (and Mach-O) the definition is weak in every file that includes this header, so the linker keeps one per
 * image and no file needs to be added to a build that links the module on its own (a test, libjvm.so).  The
 * link-once section makes an ELF linker drop the other files' storage too, not only their symbol: the structure
 * is 15 MB.  Windows PE does not merge weak data symbols, so there luna_vm is declared extern here and strongly
 * defined once in src/arm.c; Windows targets including this header must link arm.o. */
#ifdef _WIN32
extern struct luna_vm luna_vm;
#else
#ifdef __ELF__
__attribute__((weak, section(".gnu.linkonce.b.luna_vm")))
#else
__attribute__((weak))
#endif
struct luna_vm luna_vm = {.activity_lock = PTHREAD_MUTEX_INITIALIZER};
#endif

static inline void *luna_vm_module_create(int id, size_t size, void (*init)(void *))
{
  void *fresh = calloc(1, size), *none = NULL;
  if (!fresh) abort();
  init(fresh);
  if (atomic_compare_exchange_strong_explicit(&luna_vm.module[id], &none, fresh, memory_order_acq_rel,
                                              memory_order_acquire))
    return fresh;
  free(fresh);   /* another thread published first */
  return none;
}
/* The module's state for this VM, created and initialised on first use. */
static inline void *luna_vm_module(int id, size_t size, void (*init)(void *))
{
  void *state = atomic_load_explicit(&luna_vm.module[id], memory_order_acquire);
  return state ? state : luna_vm_module_create(id, size, init);
}
void *luna_vm_module_ext(int id, size_t size, void (*init)(void *));   /* prototype for arm.c's definition */
/* The C++ lookup (luna_vm_module_ext) is defined once, strongly, in arm.c: a weak function cannot be exported
 * from a PE image (ld: "cannot export ...: symbol wrong type"). */
#endif   /* !__cplusplus */
#endif

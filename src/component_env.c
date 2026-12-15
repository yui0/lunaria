/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 * SPDX-License-Identifier: MPL-2.0
 */

/* Only calls from the component image are wrapped. Host libraries still
 * see the host environment. Readers may keep a returned string across a
 * later update, so publish immutable entries for the lifetime of the VM. */
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct variable {
  struct variable *next;
  char *value;
  char key[];
};
static _Atomic(struct variable *) variables[256];
static pthread_mutex_t writer = PTHREAD_MUTEX_INITIALIZER;

static unsigned bucket(const char *key)
{
  uint32_t hash = 0;
  while (*key) hash = hash * 31 + (unsigned char)*key++;
  return hash & 255;
}

char *__wrap_getenv(const char *key)
{
  struct variable *v = atomic_load_explicit(&variables[bucket(key)], memory_order_acquire);
  for (; v; v = v->next)
    if (!strcmp(v->key, key)) return v->value;
  return NULL;
}

static int update(const char *key, const char *value, int overwrite)
{
  if (!key || !*key || strchr(key, '=')) {
    errno = EINVAL;
    return -1;
  }
  pthread_mutex_lock(&writer);
  const char *old = __wrap_getenv(key);
  if (old ? (!overwrite || (value && !strcmp(old, value))) : !value) {
    pthread_mutex_unlock(&writer);
    return 0;
  }
  size_t n = strlen(key) + 1, m = value ? strlen(value) + 1 : 0;
  struct variable *v = malloc(sizeof *v + n + m);
  if (!v) {
    pthread_mutex_unlock(&writer);
    return -1;
  }
  unsigned slot = bucket(key);
  memcpy(v->key, key, n);
  v->value = value ? memcpy(v->key + n, value, m) : NULL;
  v->next = atomic_load_explicit(&variables[slot], memory_order_relaxed);
  atomic_store_explicit(&variables[slot], v, memory_order_release);
  pthread_mutex_unlock(&writer);
  return 0;
}

int __wrap_setenv(const char *key, const char *value, int overwrite)
{
  return update(key, value, overwrite);
}

int __wrap_unsetenv(const char *key)
{
  return update(key, NULL, 1);
}

/* JNI host methods are found by name. Resolve them against this VM's
 * jvm.c and jni_stubs.c before consulting the executable. */
void *luna_component_image;
extern void *__real_luna_os_library_symbol(void *, const char *);
void *__wrap_luna_os_library_symbol(void *handle, const char *name)
{
  if (!handle && luna_component_image) {
    void *method = __real_luna_os_library_symbol(luna_component_image, name);
    if (method) return method;
  }
  return __real_luna_os_library_symbol(handle, name);
}

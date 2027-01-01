/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * The part of lunaria_os.h that macOS and Linux provide the same way.
 * Included once by each of lunaria_mac.c and lunaria_linux.c, after their own
 * headers; what differs between the two stays there.
 */
#ifndef LUNARIA_POSIX_H
#define LUNARIA_POSIX_H
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <locale.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include "lunaria_os.h"

int luna_os_setenv(const char *name, const char *value, int overwrite)
{
  if (!name || !*name || strchr(name, '=') || !value) {
    errno = EINVAL;
    return -1;
  }
  return setenv(name, value, overwrite);
}

const char *luna_meta_get(const char *name)
{
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  static struct luna_meta_entry {
    char *name;
    char *value;
    struct luna_meta_entry *next;
  } *cache;
  if (!name || !*name) return NULL;
  const char *env = getenv(name);
  if (env) return env;
  const char *dir = getenv("LUNARIA_META_DIR");
  if (!dir || !*dir) return NULL;
  pthread_mutex_lock(&lock);
  for (struct luna_meta_entry *e = cache; e; e = e->next) {
    if (!strcmp(e->name, name)) {
      const char *val = e->value;
      pthread_mutex_unlock(&lock);
      return val;
    }
  }
  pthread_mutex_unlock(&lock);

  /* Perform file I/O outside the lock to keep lock hold times short. */
  char *val = NULL;
  size_t plen = strlen(dir) + 1 + strlen(name) + 1;
  char *path = malloc(plen);
  if (path) {
    snprintf(path, plen, "%s/%s", dir, name);
    FILE *fp = fopen(path, "rb");
    free(path);
    if (fp) {
      if (!fseek(fp, 0, SEEK_END)) {
        long sz = ftell(fp);
        if (sz >= 0 && sz <= 64 * 1024 * 1024 && !fseek(fp, 0, SEEK_SET)) {
          val = malloc((size_t)sz + 1);
          if (val && fread(val, 1, (size_t)sz, fp) == (size_t)sz) {
            val[sz] = '\0';
          } else {
            free(val);
            val = NULL;
          }
        }
      }
      fclose(fp);
    }
  }

  pthread_mutex_lock(&lock);
  for (struct luna_meta_entry *e = cache; e; e = e->next) {
    if (!strcmp(e->name, name)) {
      const char *cached = e->value;
      pthread_mutex_unlock(&lock);
      free(val);
      return cached;
    }
  }
  struct luna_meta_entry *e = malloc(sizeof *e);
  if (e) {
    e->name = strdup(name);
    e->value = val;
    if (e->name) {
      e->next = cache;
      cache = e;
    } else {
      free(e);
    }
  }
  pthread_mutex_unlock(&lock);
  return val;
}

static unsigned netif_prefix(const struct sockaddr *mask, size_t len)
{
  if (!mask) return 0;
  const uint8_t *bytes = mask->sa_family == AF_INET
                         ? (const uint8_t *)&((const struct sockaddr_in *)mask)->sin_addr
                         : (const uint8_t *)&((const struct sockaddr_in6 *)mask)->sin6_addr;
  unsigned bits = 0;
  for (size_t i = 0; i < len; ++i)
    for (int b = 7; b >= 0 && (bytes[i] >> b & 1); --b) ++bits;
  return bits;
}

int luna_os_random(void *buffer, size_t length)
{
  if (length && !buffer) {
    errno = EFAULT;
    return -1;
  }
  if (length) arc4random_buf(buffer, length);
  return 0;
}

void *luna_os_library_open(const char *path)
{
  return dlopen(path, RTLD_LAZY | RTLD_GLOBAL);
}

void *luna_os_library_open_local(const char *path)
{
  return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}

const char *luna_os_library_error(void)
{
  const char *error = dlerror();
  return error ? error : "unknown loader error";
}

void *luna_os_library_symbol(void *handle, const char *name)
{
  return dlsym(handle ? handle : RTLD_DEFAULT, name);
}

void luna_os_library_close(void *handle)
{
  if (handle) dlclose(handle);
}

int luna_os_backtrace(void **frames, int capacity)
{
  return frames && capacity > 0 ? backtrace(frames, capacity) : 0;
}

void luna_os_backtrace_print(void *const *frames, int count)
{
  if (frames && count > 0) backtrace_symbols_fd(frames, count, 2);
}

static int luna_prot_to_host(int prot)
{
  int p = 0;
  if (prot & LUNA_PROT_READ)  p |= PROT_READ;
  if (prot & LUNA_PROT_WRITE) p |= PROT_WRITE;
  if (prot & LUNA_PROT_EXEC)  p |= PROT_EXEC;
  return p ? p : PROT_NONE;
}

int luna_os_release(void *addr, size_t len)
{
  return munmap(addr, len);
}

int luna_os_protect(void *addr, size_t len, int prot)
{
  return mprotect(addr, len, luna_prot_to_host(prot));
}

size_t luna_os_page_size(void)
{
  long v = sysconf(_SC_PAGESIZE);
  return v > 0 ? (size_t)v : 4096u;
}

int luna_os_memory_lock(void *addr, size_t len, int unlock)
{
  return unlock ? munlock(addr, len) : mlock(addr, len);
}

int luna_os_sync_all(void)
{
  sync();
  return 0;
}

void luna_os_yield(void)
{
  sched_yield();
}

uint64_t luna_os_monotonic_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t luna_os_realtime_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void luna_fs_copy(luna_os_fs_info *out, const struct statvfs *st)
{
  out->f_bsize = st->f_bsize;
  out->f_frsize = st->f_frsize;
  out->f_blocks = st->f_blocks;
  out->f_bfree = st->f_bfree;
  out->f_bavail = st->f_bavail;
  out->f_files = st->f_files;
  out->f_ffree = st->f_ffree;
  out->f_favail = st->f_favail;
  out->f_fsid = st->f_fsid;
  out->f_flag = st->f_flag;
  out->f_namemax = st->f_namemax;
}

int luna_os_statfs(const char *path, luna_os_fs_info *out)
{
  if (!path || !out) {
    errno = EINVAL;
    return -1;
  }
  struct statvfs st;
  if (statvfs(path, &st) != 0) return -1;
  luna_fs_copy(out, &st);
  return 0;
}

int luna_os_fstatfs(int fd, luna_os_fs_info *out)
{
  if (!out) {
    errno = EINVAL;
    return -1;
  }
  struct statvfs st;
  if (fstatvfs(fd, &st) != 0) return -1;
  luna_fs_copy(out, &st);
  return 0;
}

uint32_t luna_os_lrand48(void) {
  return (uint32_t)lrand48();
}

void luna_os_srand48(int32_t seed) {
  srand48((long)seed);
}

void luna_os_locale_free(luna_os_locale locale)
{
  if (locale) freelocale((locale_t)locale);
}

int luna_os_locale_use(luna_os_locale locale)
{
  return uselocale(locale ? (locale_t)locale : LC_GLOBAL_LOCALE) ? 0 : -1;
}

int luna_os_time_break(int64_t seconds, int local, struct tm *result, int64_t *offset)
{
  time_t value = (time_t)seconds;
  if ((int64_t)value != seconds) {
    errno = EOVERFLOW;
    return -1;
  }
  if (!(local ? localtime_r(&value, result) : gmtime_r(&value, result))) return -1;
  *offset = (int64_t)result->tm_gmtoff;
  return 0;
}

char *luna_os_strptime(const char *input, const char *format, struct tm *value, long *gmtoff)
{
  value->tm_gmtoff = *gmtoff;
  char *end = strptime(input, format, value);
  *gmtoff = value->tm_gmtoff;
  return end;
}

int luna_os_time_make(struct tm *value, int64_t *seconds, int64_t *offset)
{
  int saved = errno;
  errno = 0;
  time_t result = mktime(value);
  if (result == (time_t)-1 && errno) return -1;
  *seconds = (int64_t)result;
  *offset = (int64_t)value->tm_gmtoff;
  errno = saved;
  return 0;
}

int luna_os_time_make_utc(struct tm *value, int64_t *seconds)
{
  int saved = errno;
  errno = 0;
  value->tm_isdst = 0;
  time_t result = timegm(value);
  if (result == (time_t)-1 && errno) return -1;
  *seconds = (int64_t)result;
  errno = saved;
  return 0;
}

int luna_os_unsetenv(const char *name) {
  return unsetenv(name);
}

intptr_t luna_os_command_pipe_open(const char *path)
{
  if (mkfifo(path, 0600) && errno != EEXIST) return -1;
  return open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
}

void luna_os_command_pipe_close(intptr_t pipe) {
  close((int)pipe);
}

void *luna_os_library_loaded_symbol(const char *module, const char *name)
{
  void *handle = dlopen(module, RTLD_LAZY | RTLD_NOLOAD);
  if (!handle) return NULL;
  void *symbol = dlsym(handle, name);
  dlclose(handle);
  return symbol;
}

#endif

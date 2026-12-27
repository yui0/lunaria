/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/* Host file management: process scratch files and persistent guest links. */
#ifndef LUNARIA_FILE_H
#define LUNARIA_FILE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "lunaria_os.h"
#ifdef __cplusplus
extern "C" {
#endif

/* ZIP reader shared by APK and IPA loading (apk.c). */
struct zip;
struct zip *luna_archive_open(const char *);
void luna_archive_close(struct zip *);
const char *luna_archive_name(const struct zip *, size_t);
unsigned char *luna_archive_read(struct zip *, const char *, size_t *);
unsigned char *luna_archive_read_path(const char *, const char *, size_t *);

/* Return true to stop before writing and read the member in memory instead. */
typedef bool (*luna_archive_probe)(const uint8_t *first, size_t length, uint64_t total);
enum { LUNA_ARCHIVE_BUFFER = 1 };
int luna_archive_unique(struct zip *);
unsigned char *luna_archive_read_at(struct zip *, size_t, size_t *);
int luna_archive_copy_at(struct zip *, size_t, FILE *, luna_archive_probe);

struct luna_cookie_io {
  ptrdiff_t (*read)(void *,void *,size_t);
  ptrdiff_t (*write)(void *,const void *,size_t);
  int (*seek)(void *,int64_t *,int);
  int (*close)(void *);
};
/* On success fclose owns cookie through close. On failure ownership stays
 * with the caller, and no guest close callback has run. */
FILE *luna_cookie_file_open(void *cookie,const struct luna_cookie_io *io);
/* Flush pending output only, not an input stream's read-ahead cursor.
 * Caller must not hold a guest execution/table lock: FILE locks can call back. */
int luna_stdio_flush_output(FILE *stream);
/* Linux/Android allocation flags; performs a real host allocation. */
int luna_file_allocate(int fd,int mode,int64_t offset,int64_t length);

int luna_temp_path(char *path,size_t capacity,const char *name);
int luna_temp_mkstemp(char *pattern,size_t capacity);
char *luna_temp_mkdtemp(char *pattern,size_t capacity);

typedef const char *(*luna_symlink_mapper)(const char *,char *,size_t);
/* Android java.io.File pathname syntax (independent of host OS and storage
 * mappings). Returned strings are allocated; callers free them. */
char *luna_java_file_normalize(const char *path);
char *luna_java_file_resolve(const char *parent,const char *child);
/* Canonicalize a logical path across mounts, including nonexistent names.
 * Resolve links before '..', then project existing targets into that namespace. */
char *luna_file_canonical_namespace(const char *path,char *out,size_t capacity,
                                    luna_symlink_mapper mapper,luna_symlink_mapper reverse);
/* Return nonzero for modeled inodes, projecting guest uid/gid/mode.
 * Unmanaged host scratch paths retain host semantics. */
typedef int (*luna_file_inode_mapper)(const char *,luna_file_info *);
void luna_file_set_credentials(unsigned uid,unsigned gid,luna_file_inode_mapper mapper);
void luna_file_swap_credentials(unsigned *uid,unsigned *gid);
/* The directory holding the guest's filesystem: the host directories above it are not DAC-checked. */
void luna_file_set_namespace_root(const char *root);
/* Mandatory access control, the second check an Android kernel makes after the mode bits:
 * SELinux can refuse what the owner/group/other bits allow.  The hook gets the path and the
 * access wanted (4 read, 2 write, 1 search/execute) and returns non-zero to refuse it. */
typedef int (*luna_file_mac_check)(const char *,int);
void luna_file_set_mac(luna_file_mac_check check);

/* What a directory looks like to the guest, where the host's backing directory differs from
 * the device's layout.  hide() names entries of the directory <dir> (a host path) the guest
 * must not see; extra() names (and gives the d_type of), by index, entries the device has and the host directory lacks
 * (NULL ends the list). */
typedef int (*luna_file_dir_hide)(const char *dir,const char *name);
typedef const char *(*luna_file_dir_extra)(const char *dir,unsigned index,unsigned char *type);
void luna_file_set_dir_view(luna_file_dir_hide hide,luna_file_dir_extra extra);
void luna_symlink_set_mapper(luna_symlink_mapper mapper,luna_symlink_mapper reverse);
int luna_symlink_namespace(const char *path,char *out,size_t capacity,luna_symlink_mapper raw);
int luna_symlink_create(const char *target,const char *path);
int luna_symlink_resolve(const char *path,char *out,size_t capacity,int follow);
int luna_symlink_openat(int dirfd,const char *path,int flags,unsigned mode);
int luna_symlink_open(const char *path,int flags,unsigned mode);
int luna_symlink_mkdir(const char *path,unsigned mode);
int luna_symlink_mkdirat(int dirfd,const char *path,unsigned mode);
int luna_symlink_link(const char *from,const char *to);
int luna_symlink_chmodat(int dirfd,const char *path,unsigned mode,int flags);
int luna_symlink_timesat(int dirfd,const char *path,const luna_file_time times[2],int flags);
int luna_symlink_set_modified(const char *path,int64_t milliseconds);
int luna_file_stat_follow(const char *path,struct stat *info);
FILE *luna_symlink_fopen(const char *path,const char *mode);
int luna_symlink_fd_info(int fd,luna_file_info *info);
int luna_symlink_fd_chmod(int fd,unsigned mode);
int luna_symlink_infoat(int dirfd,const char *path,luna_file_info *info,int flags);
int luna_symlink_unlinkat(int dirfd,const char *path,int flags);
int luna_symlink_unlink(const char *path);
int luna_symlink_rename(const char *from,const char *to);
int luna_symlink_renameat(int fromfd,const char *from,int tofd,const char *to);
ptrdiff_t luna_symlink_readlink(const char *path,char *out,size_t capacity);
int luna_symlink_accessat(int dirfd,const char *path,int mode,int flags);
int luna_symlink_access(const char *path,int mode);
char *luna_symlink_realpath(const char *path,char *out,size_t capacity);
luna_directory *luna_symlink_directory_open(const char *path);
luna_directory *luna_symlink_directory_open_fd(int fd);
luna_directory_entry *luna_symlink_directory_read(luna_directory *dir);
int luna_symlink_directory_close(luna_directory *dir);
/* Device directories created before Android application processes. */
int luna_android_fs_prepare(const char *root);
void luna_android_mount_device(const char *path,luna_file_info *info);
int luna_android_fs_inode(const char *guest_path, luna_file_info *info);
/* ---- CA certificates (luna_certs.c) ---- */

/* Caller owns the stream. Respects the host OpenSSL CA-file configuration. */
FILE *luna_certs_open_system_bundle(void);
/* Existing directory, PEM input. Both OpenSSL hash generations are indexed;
 * collisions get consecutive suffixes. Returns certificate count or -1. */
int luna_certs_make_hash_cache(FILE *source,const char *directory);

/* ---- Read-ahead for immutable assets ---- */

/* Immutable asset read-ahead. The reader uses positional I/O; this cache
 * changes neither its descriptor's cursor nor the caller's seek position. */
struct luna_read_cache {
  unsigned char *bytes;
  uint64_t offset;
  uint32_t valid, capacity;
};
typedef ptrdiff_t (*luna_read_at_fn)(void *, void *, size_t, uint64_t);
#define LUNA_READ_CACHE_BYTES (64u * 1024u)
static inline void luna_read_cache_clear(struct luna_read_cache *cache)
{
  free(cache->bytes);
  memset(cache, 0, sizeof *cache);
}
static inline ptrdiff_t luna_read_cache_read(struct luna_read_cache *cache,
    luna_read_at_fn reader, void *context, uint64_t offset, uint64_t length,
    void *destination, size_t count)
{
  if (offset >= length || !count) return 0;
  uint64_t remaining = length - offset;
  if (remaining < count) count = (size_t)remaining;
  if (count >= LUNA_READ_CACHE_BYTES)
    return reader(context, destination, count, offset);

  size_t done = 0;
  while (done < count) {
    uint64_t index = offset - cache->offset;
    if (offset < cache->offset || index >= cache->valid) {
      size_t request = length - offset < LUNA_READ_CACHE_BYTES
                       ? (size_t)(length - offset) : LUNA_READ_CACHE_BYTES;
      if (request > cache->capacity) {
        /* Start with just the remaining window. Grow at most once on a
         * backward seek, never beyond the immutable asset's length. */
        uint64_t wanted = cache->bytes ? length : request;
        size_t capacity = wanted < LUNA_READ_CACHE_BYTES ? (size_t)wanted : LUNA_READ_CACHE_BYTES;
        unsigned char *bytes = (unsigned char *)malloc(capacity);
        if (!bytes) return done ? (ptrdiff_t)done : reader(context, destination, count, offset);
        free(cache->bytes);
        cache->bytes = bytes;
        cache->capacity = (uint32_t)capacity;
      }
      ptrdiff_t received = reader(context, cache->bytes, request, offset);
      /* The reader may overwrite the old bytes before returning an error. */
      cache->valid = 0;
      if (received <= 0) return done ? (ptrdiff_t)done : received;
      cache->offset = offset;
      cache->valid = (uint32_t)received;
      index = 0;
    }
    size_t available = cache->valid - (size_t)index;
    size_t take = count - done < available ? count - done : available;
    unsigned char *out = (unsigned char *)destination + done;
    if (take == 1) *out = cache->bytes[index];
    else memcpy(out, cache->bytes + index, take);
    offset += take;
    done += take;
  }
  return (ptrdiff_t)done;
}

/* Read-only bytes of a file or archive member. Installed packages are mapped:
 * their pages are clean, shared with the page cache and cost no private memory.
 * Bytes that had to be inflated, or whose file may change, are a heap copy. */
struct luna_view {
  const uint8_t *data;
  size_t size;
  void *base;      /* the mapping when mapped != 0, otherwise the heap block */
  size_t mapped;
};
static inline void luna_view_release(struct luna_view *view)
{
  if (view->mapped) (void)luna_os_release(view->base, view->mapped);
  else free(view->base);
  memset(view, 0, sizeof *view);
}
/* Map size bytes of an open file from offset. The range must lie in the file,
 * and the file must not change. */
static inline bool luna_view_map_fd(struct luna_view *view, int fd,
                                    uint64_t offset, uint64_t size)
{
  memset(view, 0, sizeof *view);
  /* Windows places views on 64 KiB boundaries; that suits every page size. */
  const uint64_t skip = offset & 0xffffu;
  if (!size || size > SIZE_MAX - skip) return false;
  const size_t length = (size_t)(size + skip);
  void *base = luna_os_map_file(NULL, length, LUNA_PROT_READ, fd, offset - skip, 0);
  if (!base) return false;
  view->base = base;
  view->mapped = length;
  view->data = (const uint8_t *)base + skip;
  view->size = (size_t)size;
  return true;
}
/* The same by path; size 0 means up to the end. */
static inline bool luna_view_map(struct luna_view *view, const char *path,
                                 uint64_t offset, uint64_t size)
{
  memset(view, 0, sizeof *view);
  luna_file_info info;
  if (luna_file_infoat(LUNA_AT_FDCWD, path, &info, 0) || (info.mode & 0170000) != 0100000 ||
      info.size <= 0 || offset >= (uint64_t)info.size) return false;
  const uint64_t rest = (uint64_t)info.size - offset;
  if (!size) size = rest;
  if (size > rest) return false;
  int fd = luna_file_open(path, O_RDONLY, 0);
  if (fd < 0) return false;
  const bool mapped = luna_view_map_fd(view, fd, offset, size);
  (void)luna_fd_close(fd);
  return mapped;
}
/* The first member with this name: mapped in place when it is stored on a
 * four-byte boundary (as zipalign leaves it), otherwise read into memory. */
bool luna_archive_view(struct luna_view *view, const char *archive, const char *name);
#ifdef __cplusplus
}
#endif
#endif

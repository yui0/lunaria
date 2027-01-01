/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * In-process APK installer/launcher. No shell or external extractor.
 * * The archive remains byte-for-byte intact; inst/ is the Android installed view.
 */
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#include "lunaria_os.h"
#include "luna_vm.h"
#include "arm_exec.h"
#include "lunaria_file.h"
#include "dvm/dvm_lib.h"
#include "luna_boot.h"
#include "jvm/jvm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <fcntl.h>
#include <errno.h>
#include <inttypes.h>
#include <zlib.h>
#include <pthread.h>
#include <stdatomic.h>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
#endif
#define APK_PATH 4096
#define ZIP_MAX_ENTRIES 1000000
#define APK_META 65536
#define APK_MAX_MANIFEST (16u*1024u*1024u)
static int android_system_fonts(const char *root);
static int android_system_bin(const char *root);
static int copy_system_image(const char *src, const char *dst);
int stbi_write_png(const char *path, int w, int h, int comp, const void *data, int stride);   /* stb_image_write, in luna_overlay.c */
/* The reason a launch failed, for the window: started from an icon, stderr is
 * read by nobody. */
static _Thread_local char last_error[APK_PATH * 2 + 256];
static bool launch_in_window;
static int apk_error(const char *format, ...)
{
  va_list ap;
  va_start(ap, format);
  vsnprintf(last_error, sizeof last_error, format, ap);
  va_end(ap);
  fprintf(stderr, "[apk] %s\n", last_error);
  return -1;
}
static _Thread_local char corrupt_member[APK_PATH];

static int archive_corrupt(const char *detail)
{
  snprintf(corrupt_member, sizeof corrupt_member, "%s", detail);
  return apk_error("corrupt ZIP: %s", detail);
}

void luna_archive_show_failure(void)
{
  if (*corrupt_member) luna_launcher_error("Cannot open damaged archive", corrupt_member);
  else if (launch_in_window)
    luna_launcher_error("Cannot start the application", *last_error ? last_error : "Start lunaria from a terminal to see the log.");
  corrupt_member[0] = 0;
  launch_in_window = false;
}
static int path_join(char *out, size_t cap, const char *first, const char *second)
{
  int n = snprintf(out, cap, "%s%s%s", first, *first && first[strlen(first) -1] != '/' ? "/" : "", second);
  return n < 0 || (size_t)n >= cap ? apk_error("path too long") : 0;
}
static bool exists(const char *path)
{
  return luna_file_accessat(LUNA_AT_FDCWD, path, 0, 0) == 0;
}
static bool directory(const char *path)
{
  luna_file_info st;
  return !luna_file_infoat(LUNA_AT_FDCWD, path, &st, 0) && (st.mode & 0170000) == 0040000;
}
static int mkdirs(const char *path)
{
  char p[APK_PATH];
  if (strlen(path) >= sizeof p)
    return -1;
  strcpy(p, path);
  char *begin = p + 1;
#ifdef _WIN32
  if (p[0] == '/' && p[1] == '/') {
    char *server = strchr(p + 2, '/');
    char *share = server ? strchr(server + 1, '/') : NULL;
    if (!share)
      return directory(p) ? 0 : apk_error("cannot access share: %s", p);
    begin = share + 1;
  }
#endif
  for (char *s = begin;; s++) {
    if (*s != '/' && *s)
      continue;
    char c = *s;
    *s = 0;
    if (*p && !(strlen(p) == 2 && p[1] == ':') && !directory(p) && luna_file_mkdir(p, 0700)) {
      int error = errno;
      /* Another launcher may have created the directory after our check. */
      if (error != EEXIST || !directory(p)) {
        luna_file_info info;
        if (error == EEXIST && !luna_file_infoat(LUNA_AT_FDCWD, p, &info, LUNA_AT_NOFOLLOW) &&
            (info.mode & 0170000) == 0120000) {
          char target[APK_PATH];
          const long n = (long)luna_file_readlink(p, target, sizeof target - 1);
          target[n > 0 ? n : 0] = 0;
          return apk_error("cannot access directory symlink %s%s%s: target is unavailable or is not a directory; check the target drive",
                           p, n > 0 ? " -> " : "", target);
        }
        return apk_error("cannot create %s: %s", p, strerror(error));
      }
    }
    *s = c;
    if (!c)
      break;
  }
  return 0;
}
static FILE *open_file(const char *path, const char *mode)
{
  int fd = luna_file_open(path, *mode == 'r' ? O_RDONLY : O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0)
    return NULL;
  FILE *f = fdopen(fd, mode);
  if (!f)
    luna_fd_close(fd);
  return f;
}
static int seek_file(FILE *f, uint64_t at)
{
  if (at > INT64_MAX)
    return -1;
#ifdef _WIN32
  return _fseeki64(f, (int64_t)at, SEEK_SET);
#else
  return fseeko(f, (off_t)at, SEEK_SET);
#endif
}
static uint16_t le16(const unsigned char *p)
{
  return (uint16_t)(p[0] | (p[1] << 8));
}
static uint32_t le32(const unsigned char *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t le64(const unsigned char *p)
{
  return le32(p) | ((uint64_t)le32(p + 4) << 32);
}
struct zip_entry {
  char *name;
  uint64_t offset, compressed, size;
  uint32_t crc;
  uint16_t method;
  bool encrypted, symlink;
};
/* Keep names stable while indexing, including AAB path suffixes. */
struct zip_name_block {
  struct zip_name_block *previous;
  size_t available;
  char data[];
};
struct zip {
  FILE *f;
  struct zip_name_block *blocks;
  struct zip_entry *entries;
  struct zip_entry *manifest, *bundle_manifest;
  bool bundle_config;
  size_t count;
  uint64_t size, origin;
};
static int zip_seek(struct zip *z, uint64_t offset)
{
  if (offset > z->size || offset > UINT64_MAX - z->origin) return -1;
  return seek_file(z->f, z->origin + offset);
}
static void zip_clear_index(struct zip *z)
{
  while (z->blocks) {
    struct zip_name_block *block = z->blocks;
    z->blocks = block->previous;
    free(block);
  }
  free(z->entries);
  *z = (struct zip){.f = z->f, .size = z->size, .origin = z->origin};
}
static void zip_close(struct zip *z)
{
  zip_clear_index(z);
  if (z->f) fclose(z->f);
  *z = (struct zip){0};
}
/* ZIP64 stores only the fields whose central header has a sentinel,
 * in uncompressed size, compressed size, local header offset order. */
static bool zip_extra(struct zip_entry *e, const unsigned char *extra, size_t size)
{
  bool have64 = false;
  while (size >= 4) {
    size_t len = le16(extra + 2);
    if (len > size - 4) return false;
    if (le16(extra) == 1) {
      uint64_t *fields[] = {&e->size, &e->compressed, &e->offset};
      size_t at = 0;
      for (size_t i = 0; i < 3; ++i) {
        if (*fields[i] != UINT32_MAX) continue;
        if (len - at < 8) return false;
        *fields[i] = le64(extra + 4 + at);
        at += 8;
      }
      have64 = true;
    }
    extra += 4 + len;
    size -= 4 + len;
  }
  return have64 || (e->size != UINT32_MAX && e->compressed != UINT32_MAX && e->offset != UINT32_MAX);
}

static struct arm_zip_metadata zip_metadata(const struct zip_entry *entry)
{
  return (struct arm_zip_metadata) {
    .size = entry->size, .compressed_size = entry->compressed,
    .crc = entry->crc, .method = entry->method
  };
}

/* Java readers consume the directory once. Only extraction needs an index. */
struct zip_listing {
  const char *wanted;
  struct zip_entry match;
  bool names_only, manifest_only;
  char **names;
  struct arm_zip_metadata *meta;
};

static char *zip_name_space(struct zip *z, size_t bytes, uint64_t bound)
{
  struct zip_name_block *block = z->blocks;
  if (!block || block->available < bytes) {
    size_t capacity = bound < 65536 ? (size_t)bound : 65536;
    if (capacity < bytes) return NULL;
    block = malloc(sizeof *block + capacity);
    if (!block) return NULL;
    block->previous = z->blocks;
    block->available = capacity;
    z->blocks = block;
  }
  block->available -= bytes;
  return block->data + block->available;
}

/* Reuse the EOCD search buffer. A returned span lasts until the next refill. */
struct zip_window {
  unsigned char *data;
  uint64_t start, end, limit;
  size_t capacity;
};
static const unsigned char *zip_span(struct zip *z, struct zip_window *w, uint64_t pos, size_t n)
{
  if (pos > w->limit || n > w->limit - pos) return NULL;
  if (n > w->capacity) {
    unsigned char *data = realloc(w->data, n);
    if (!data) return NULL;
    w->data = data;
    w->capacity = n;
  }
  if (pos < w->start || pos + n > w->end) {
    size_t bytes = w->limit - pos < w->capacity ? (size_t)(w->limit - pos) : w->capacity;
    if (zip_seek(z, pos) || fread(w->data, 1, bytes, z->f) != bytes) return NULL;
    w->start = pos;
    w->end = pos + bytes;
  }
  return w->data + (size_t)(pos - w->start);
}

/* Index a bounded ZIP view, including a stored APK inside an XAPK. */
static int zip_index(struct zip *z, const char *path, struct zip_listing *list)
{
  struct zip_window window = {.limit = z->size};
  if (z->size < 22) goto fail;
  /* Most archives have no comment. Search the full 16-bit comment range
   * only if the last page does not contain a complete end record. */
  size_t max_tail = z->size < 65557 ? (size_t)z->size : 65557;
  size_t tail = max_tail < 4096 ? max_tail : 4096;
  const unsigned char *buf = zip_span(z, &window, z->size - tail, tail);
  if (!buf) goto fail;
  const unsigned char *end;
  for (size_t comment = 0; ; ++comment) {
    if (comment + 22 > tail) {
      if (tail == max_tail) goto fail;
      tail = max_tail;
      buf = zip_span(z, &window, z->size - tail, tail);
      if (!buf) goto fail;
    }
    end = buf + tail - 22 - comment;
    if (le32(end) == 0x06054b50 && le16(end + 20) == comment) break;
  }
  if (le16(end + 4) || le16(end + 6)) goto fail;
  uint64_t count = le16(end + 10), cd = le32(end + 16), cd_size = le32(end + 12);
  if (count == 65535 || cd == UINT32_MAX || cd_size == UINT32_MAX) {
    uint64_t eocd = z->size - 22 - le16(end + 20);
    if (eocd < 20) goto fail;
    const unsigned char *loc = zip_span(z, &window, eocd - 20, 20);
    if (!loc || le32(loc) != 0x07064b50 || le32(loc + 4) || le32(loc + 16) != 1) goto fail;
    const unsigned char *rec = zip_span(z, &window, le64(loc + 8), 56);
    if (!rec || le32(rec) != 0x06064b50 || le32(rec + 16) || le32(rec + 20)) goto fail;
    count = le64(rec + 32);
    cd_size = le64(rec + 40);
    cd = le64(rec + 48);
  }
  if (count > ZIP_MAX_ENTRIES || count > cd_size / 47 || cd > z->size || cd_size > z->size - cd || count > SIZE_MAX / sizeof(*z->entries))
    goto fail;
  window.limit = cd + cd_size;
  if (cd_size > window.capacity && !zip_span(z, &window, cd, cd_size < 65536 ? (size_t)cd_size : 65536))
    goto fail;
  const bool manifests = list && list->manifest_only;
  if (manifests) {
    /* Two manifests and the resource table, first occurrence only. */
    z->entries = malloc(3 * sizeof *z->entries);
    if (!z->entries) goto fail;
  } else if (!list) {
    z->entries = malloc((size_t)count * sizeof *z->entries);
    if (count && !z->entries) goto fail;
  } else if (!list->wanted) {
    list->names = calloc(count + 1, sizeof *list->names);
    if (!list->names) goto fail;
    if (!list->names_only) {
      list->meta = calloc(count + 1, sizeof *list->meta);
      if (!list->meta) goto fail;
    }
  }
  const size_t wanted = list && list->wanted ? strlen(list->wanted) : 0;
  bool resources = false;
  uint64_t pos = cd;
  for (uint64_t i = 0; i < count; i++) {
    const unsigned char *h = zip_span(z, &window, pos, 46);
    if (!h || le32(h) != 0x02014b50 || le16(h + 34)) goto fail;
    size_t nl = le16(h + 28), xl = le16(h + 30), cl = le16(h + 32);
    size_t record = 46 + nl + xl + cl;
    uint64_t remaining = window.limit - pos;
    if (!nl || nl >= APK_PATH || record + 47 * (count - i - 1) > remaining) goto fail;
    struct zip_entry current;
    struct zip_entry *e = list ? &current : &z->entries[i];
    e->encrypted = (le16(h + 8) & 1) != 0;
    e->method = le16(h + 10);
    e->crc = le32(h + 16);
    e->compressed = le32(h + 20);
    e->size = le32(h + 24);
    e->symlink = (le16(h + 40) & 0170000) == 0120000;
    e->offset = le32(h + 42);
    const unsigned char *name = zip_span(z, &window, pos + 46, nl);
    if (!name || memchr(name, 0, nl)) goto fail;
    bool match = false;
    if (manifests) {
      e->name = NULL;
    } else if (list && list->wanted) {
      match = !list->match.name && nl == wanted && !memcmp(name, list->wanted, nl);
      e->name = (char *)list->wanted;
    } else {
      /* Each remaining 46-byte header contributes only a NUL to storage. */
      if (list) e->name = list->names[i] = malloc(nl + 1);
      else e->name = zip_name_space(z, nl + 1, remaining - 45 * (count - i));
      if (!e->name) goto fail;
      memcpy(e->name, name, nl);
      e->name[nl] = 0;
    }
    if (!list || manifests) {
      struct zip_entry *slot = manifests ? z->entries + z->count : e;
      if (nl == sizeof "AndroidManifest.xml" - 1 && !z->manifest &&
          !memcmp(name, "AndroidManifest.xml", nl)) {
        z->manifest = slot;
        if (manifests) e->name = "AndroidManifest.xml";
      } else if (nl == sizeof "base/manifest/AndroidManifest.xml" - 1 && !z->bundle_manifest &&
                 !memcmp(name, "base/manifest/AndroidManifest.xml", nl)) {
        z->bundle_manifest = slot;
        if (manifests) e->name = "base/manifest/AndroidManifest.xml";
      } else if (nl == sizeof "BundleConfig.pb" - 1 && !memcmp(name, "BundleConfig.pb", nl))
        z->bundle_config = true;
      else if (manifests && nl == sizeof "resources.arsc" - 1 && !resources &&
               !memcmp(name, "resources.arsc", nl)) {
        resources = true;
        e->name = "resources.arsc";
      }
    }
    const unsigned char *extra = xl ? zip_span(z, &window, pos + 46 + nl, xl) : NULL;
    if ((xl && !extra) || !zip_extra(e, extra, xl) ||
        e->offset > z->size || e->compressed > z->size - e->offset) goto fail;
    if (manifests && e->name) z->entries[z->count++] = *e;
    if (list && list->meta) list->meta[i] = zip_metadata(e);
    if (match) list->match = *e;
    pos += record;
  }
  if (!manifests) z->count = count;
  free(window.data);
  return 0;
fail:
  if (list && !list->wanted) {
    if (list->names)
      for (size_t i = 0; list->names[i]; ++i) free(list->names[i]);
    free(list->names);
    free(list->meta);
  }
  free(window.data);
  zip_close(z);
  return archive_corrupt(path);
}
static int zip_open_range(struct zip *z, const char *path,
                          uint64_t origin, uint64_t size, struct zip_listing *list)
{
  memset(z, 0, sizeof *z);
  luna_file_info st;
  if (luna_file_infoat(LUNA_AT_FDCWD, path, &st, 0)) return apk_error("cannot inspect %s", path);
  if (st.size < 22 ||
      origin > (uint64_t)st.size || size > (uint64_t)st.size - origin)
    return archive_corrupt(path);
  z->origin = origin;
  z->size = size ? size : (uint64_t)st.size - origin;
  z->f = open_file(path, "rb");
  if (!z->f) return apk_error("cannot open %s", path);
  return zip_index(z, path, list);
}
static int zip_open(struct zip *z, const char *path)
{
  return zip_open_range(z, path, 0, 0, NULL);
}
static struct zip_entry *zip_find(struct zip *z, const char *name)
{
  for (size_t i = 0; i < z->count; i++)
    if (!strcmp(z->entries[i].name, name))
      return z->entries + i;
  return NULL;
}
/* Java ZipEntry metadata uses the same checked ZIP64 index as installation.
 * Reading metadata must not inflate a potentially multi-gigabyte member. */
int arm_exec_zip_metadata(const char *archive, const char *name,
                          struct arm_zip_metadata *out)
{
  if (!archive || !name || !out) return 0;
  char mapped[APK_PATH];
  const char *path = arm_exec_map_guest_path(archive, mapped, sizeof mapped);
  struct zip zip = {0};
  struct zip_listing list = {.wanted = name};
  if (!path || zip_open_range(&zip, path, 0, 0, &list)) return 0;
  zip_close(&zip);
  if (!list.match.name) return 0;
  *out = zip_metadata(&list.match);
  return 1;
}

/* A metadata listing retains central-directory order and duplicates. */
static char **zip_list(const char *archive, struct arm_zip_metadata **meta, size_t *count)
{
  if (count) *count = 0;
  if (meta) *meta = NULL;
  if (!archive || !*archive) return NULL;
  char mapped[APK_PATH];
  const char *path = arm_exec_map_guest_path(archive, mapped, sizeof mapped);
  struct zip zip;
  struct zip_listing list = {.names_only = !meta};
  if (!path || zip_open_range(&zip, path, 0, 0, &list)) return NULL;
  if (count) *count = zip.count;
  if (meta) *meta = list.meta;
  zip_close(&zip);
  return list.names;
}

char **arm_exec_zip_entries(const char *archive, struct arm_zip_metadata **meta, size_t *count)
{
  if (!count || !meta) {
    if (count) *count = 0;
    if (meta) *meta = NULL;
    return NULL;
  }
  return zip_list(archive, meta, count);
}

static int compare_names(const void *a, const void *b)
{
  return strcmp(*(char *const *)a, *(char *const *)b);
}

/* For a nonempty sorted directory return the length of its strictly
 * increasing prefix. Zero means that entries are out of order. */
static size_t zip_unique_prefix(char **names, const struct zip_entry *entries, size_t n)
{
  size_t prefix = n;
  const char *previous = names ? names[0] : entries[0].name;
  for (size_t i = 1; i < n; ++i) {
    const char *name = names ? names[i] : entries[i].name;
    int order = strcmp(previous, name);
    if (order > 0) return 0;
    if (!order && prefix == n) prefix = i;
    previous = name;
  }
  return prefix;
}

/* Preserve the sorted, unique names previously returned by std::map. */
char **arm_exec_zip_list(const char *archive, size_t *count)
{
  size_t n;
  char **names = zip_list(archive, NULL, &n);
  if (count) *count = n;
  if (n < 2) return names;

  size_t used = zip_unique_prefix(names, NULL, n);
  if (!used) {
    qsort(names, n, sizeof *names, compare_names);
    used = 1;
  }
  for (size_t i = used; i < n; ++i) {
    if (!strcmp(names[used - 1], names[i])) free(names[i]);
    else names[used++] = names[i];
  }
  names[used] = NULL;
  if (count) *count = used;
  return names;
}

/* Return the last path component (empty for a directory), or NULL for
 * an invalid path. Keep the same checks on all three platforms. */
static const char *zip_safe_leaf(const char *name, size_t *length)
{
  if (!*name) return NULL;
  const char *p = name;
  while (*p) {
    const char *e = p;
    while (*e && *e != '/') {
      if ((unsigned char)*e < 32 || *e == '\\' || *e == ':') return NULL;
      ++e;
    }
    size_t n = (size_t)(e - p);
    if (!n || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.'))
      return NULL;
#ifdef _WIN32
    if (p[n - 1] == '.' || p[n - 1] == ' ')
      return NULL;
    char part[16];
    size_t b = 0;
    while (b < n && p[b] != '.' && b < sizeof(part) -1) {
      part[b] = (char)toupper((unsigned char)p[b]);
      b++;
    }
    part[b] = 0;
    if (luna_streq(part, "CON") || luna_streq(part, "PRN") || luna_streq(part, "AUX") || luna_streq(part, "NUL") ||
        (b == 4 && (!strncmp(part, "COM", 3) || !strncmp(part, "LPT", 3)) && part[3] >= '1' && part[3] <= '9'))
      return NULL;
#endif
    if (!*e) {
      *length = (size_t)(e - name);
      return p;
    }
    p = e + 1;
  }
  *length = (size_t)(p - name);
  return p;
}
/* Output is streamed: APK/OBB files can be larger than addressable memory. */
struct extraction_progress {
  uint64_t bytes, total, last_report;
  size_t files, count;
  const char *name;
};
/* Report within a large entry as well as between entries. Newlines also keep
 * redirected logs readable; throttle output to twice a second. */
static void extraction_report(struct extraction_progress *p, bool force)
{
  luna_launcher_progress(NULL, p->name, p->bytes, p->total);
  uint64_t now = luna_os_monotonic_ns();
  if (!force && now - p->last_report < UINT64_C(500000000))
    return;
  p->last_report = now;
  unsigned percent = p->total ? (unsigned)(100.0L * p->bytes / p->total) : 100;
  fprintf(stderr, "[apk] %3u%%  %.1f / %.1f MiB  (%zu/%zu files)  %s\n",
          percent, (double)p->bytes / 1048576, (double)p->total / 1048576,
          p->files, p->count, p->name ? p->name : "");
  fflush(stderr);
}
/* Stored nested APKs and streamed reads share the same member bounds. */
static bool zip_data_offset(struct zip *z, const struct zip_entry *e, uint64_t *at)
{
  unsigned char h[30];
  if ((!e->method && e->compressed != e->size) ||
      zip_seek(z, e->offset) || fread(h, 1, sizeof h, z->f) != sizeof h ||
      le32(h) != 0x04034b50) return false;
  *at = e->offset + sizeof h + le16(h + 26) + le16(h + 28);
  return *at <= z->size && e->compressed <= z->size - *at;
}

enum { ZIP_BLOCK = 65536 };
/* data is either the file writer's scratch block or the member allocation. */
static int zip_read(struct zip *z, const struct zip_entry *e, FILE *out,
                    unsigned char *data, struct extraction_progress *progress,
                    luna_archive_probe probe)
{
  if (e->encrypted || !(e->method == 0 || e->method == 8))
    return apk_error("unsupported ZIP entry: %s", e->name);
  uint64_t at;
  if (!zip_data_offset(z, e, &at) || zip_seek(z, at))
    return archive_corrupt(e->name);
  const bool deflated = e->method == 8;

  unsigned char input[ZIP_BLOCK], overflow;
  uint64_t left = e->compressed, remaining = e->size;
  uLong crc = crc32(0, NULL, 0);
  z_stream stream = {0};
  if (deflated && inflateInit2(&stream, -MAX_WBITS) != Z_OK) return -1;

  int status = 0;
  bool ended = !deflated;
  while (left || !ended) {
    if (luna_launcher_cancelled()) {
      status = apk_error("installation cancelled");
      break;
    }
    uInt capacity = ZIP_BLOCK;
    if (!out) {
      /* An exact fill may still leave a deflate end marker to consume. */
      if (!remaining) data = &overflow;
      capacity = remaining ? (uInt)(remaining < 256 * 1024 ? remaining : 256 * 1024) : 1;
    }
    size_t got;
    if (!deflated) {
      got = left < capacity ? (size_t)left : capacity;
      if (fread(data, 1, got, z->f) != got) break;
      left -= got;
    } else {
      if (!stream.avail_in && left) {
        size_t n = left < sizeof input ? (size_t)left : sizeof input;
        if (fread(input, 1, n, z->f) != n) break;
        left -= n;
        stream.next_in = input;
        stream.avail_in = (uInt)n;
      }
      stream.next_out = data;
      stream.avail_out = capacity;
      int r = inflate(&stream, Z_NO_FLUSH);
      if (r != Z_OK && r != Z_STREAM_END) break;
      got = capacity - stream.avail_out;
      if (got > remaining) break;
      if (r == Z_STREAM_END) {
        if (left || stream.avail_in) break;
        ended = true;
      }
    }
    /* Inflate may consume input without producing any bytes. Probe only
     * the first nonempty block, before anything reaches the output file. */
    if (probe && got && remaining == e->size && probe(data, got, e->size)) {
      status = LUNA_ARCHIVE_BUFFER;
      break;
    }
    crc = crc32(crc, data, (uInt)got);
    if (out && fwrite(data, 1, got, out) != got) {
      status = apk_error("cannot write %s: %s", e->name, strerror(errno));
      break;
    }
    if (!out) data += got;
    remaining -= got;
    if (progress) {
      progress->bytes += got;
      extraction_report(progress, false);
    }
  }
  if (deflated) inflateEnd(&stream);
  if (status) return status;
  if (!ended || left || remaining || crc != e->crc) return archive_corrupt(e->name);
  return 0;
}
static int zip_to_file(struct zip *z, const struct zip_entry *e, FILE *out,
                       struct extraction_progress *progress, luna_archive_probe probe)
{
  unsigned char block[ZIP_BLOCK];
  return zip_read(z, e, out, block, progress, probe);
}
static int zip_write_path(struct zip *z, const struct zip_entry *e, const char *path,
                          struct extraction_progress *progress)
{
  FILE *f = open_file(path, "wb");
  if (!f) return apk_error("cannot write %s", path);
  int result = zip_to_file(z, e, f, progress, NULL);
  if (fclose(f)) result = -1;
  if (result) luna_file_unlinkat(LUNA_AT_FDCWD, path, 0);
  return result;
}
static unsigned char *zip_entry_memory(struct zip *z, const struct zip_entry *e, size_t *size, size_t limit)
{
  if (!e || e->size > limit || e->size >= SIZE_MAX)
    return NULL;
  unsigned char *data = malloc((size_t)e->size + 1);
  if (!data)
    return NULL;
  if (zip_read(z, e, NULL, data, NULL, NULL)) {
    free(data);
    return NULL;
  }
  data[e->size] = 0;
  if (size) *size = (size_t)e->size;
  return data;
}

/* One-off ZipFile reads retain only the first matching directory record. */
unsigned char *luna_archive_read_path(const char *path, const char *name, size_t *size)
{
  if (!path || !name || !*name) return NULL;
  struct zip z;
  struct zip_listing list = {.wanted = name};
  if (zip_open_range(&z, path, 0, 0, &list)) return NULL;
  unsigned char *data = list.match.name ? zip_entry_memory(&z, &list.match, size, SIZE_MAX) : NULL;
  zip_close(&z);
  return data;
}

/* A stored member that lies on this boundary of the file is mapped, any other is
 * read. */
static bool zip_entry_view(struct zip *z, const struct zip_entry *e, struct luna_view *view,
                           unsigned align, size_t limit)
{
  memset(view, 0, sizeof *view);
  uint64_t at;
  if (!e || e->size > limit) return false;
  if (!e->encrypted && !e->method && zip_data_offset(z, e, &at) && (z->origin + at) % align == 0 &&
      luna_view_map_fd(view, fileno(z->f), z->origin + at, e->size)) return true;
  view->base = zip_entry_memory(z, e, &view->size, limit);
  view->data = view->base;
  return view->data != NULL;
}
bool luna_archive_view(struct luna_view *view, const char *path, const char *name)
{
  memset(view, 0, sizeof *view);
  struct zip z;
  struct zip_listing list = {.wanted = name};
  if (zip_open_range(&z, path, 0, 0, &list)) return false;
  const bool found = list.match.name && zip_entry_view(&z, &list.match, view, 4, SIZE_MAX);
  zip_close(&z);
  return found;
}

/* Host package readers share one checked central-directory index. */
struct zip *luna_archive_open(const char *path)
{
  struct zip *archive = malloc(sizeof *archive);
  if (archive && zip_open(archive, path)) {
    free(archive);
    return NULL;
  }
  return archive;
}
void luna_archive_close(struct zip *archive)
{
  zip_close(archive);
  free(archive);
}
const char *luna_archive_name(const struct zip *archive, size_t index)
{
  return index < archive->count ? archive->entries[index].name : NULL;
}
unsigned char *luna_archive_read(struct zip *archive, const char *name, size_t *size)
{
  return zip_entry_memory(archive, zip_find(archive, name), size, SIZE_MAX);
}
static bool zip_name_seen(const struct zip *z, const char *name, uint32_t *seen, size_t slots)
{
  /* Store a hash fragment above the one-based index so most collisions
   * need no access to the entry or its name. */
  const uint32_t index_mask = (1u << 20) - 1;
  _Static_assert(ZIP_MAX_ENTRIES < (1u << 20), "ZIP index must fit in 20 bits");
  uint32_t hash = crc32(0, (const Bytef *)name, (uInt)strlen(name));
  uint32_t tag = hash & ~index_mask;
  size_t slot = hash % slots;
  while (seen[slot]) {
    uint32_t value = seen[slot];
    if ((value & ~index_mask) == tag &&
        !strcmp(z->entries[(value & index_mask) - 1].name, name)) return true;
    if (++slot == slots) slot = 0;
  }
  seen[slot] = tag | ((uint32_t)z->count + 1);
  return false;
}

/* Only the IPA unpacker needs unique names. Keep the first occurrence in
 * directory order and release the temporary index before streaming assets. */
int luna_archive_unique(struct zip *z)
{
  if (z->count < 2) return 0;
  size_t count = z->count;
  size_t prefix = zip_unique_prefix(NULL, z->entries, count);
  /* Only unordered archives need a hash table. Zero marks an empty slot. */
  size_t slots = count + count / 2;
  uint32_t *seen = prefix ? NULL : calloc(slots, sizeof *seen);
  z->count = prefix;
  for (size_t i = prefix; i < count; ++i) {
    const char *name = z->entries[i].name;
    if (prefix) {
      if (!strcmp(z->entries[z->count - 1].name, name)) continue;
    } else if (seen) {
      if (zip_name_seen(z, name, seen, slots)) continue;
    } else {
      /* Under memory pressure scan the compacted prefix. */
      if (luna_launcher_cancelled()) return -1;
      if (zip_find(z, name)) continue;
    }
    if (z->count != i) z->entries[z->count] = z->entries[i];
    ++z->count;
  }
  free(seen);
  return 0;
}
unsigned char *luna_archive_read_at(struct zip *z, size_t index, size_t *size)
{
  return index < z->count ? zip_entry_memory(z, &z->entries[index], size, SIZE_MAX) : NULL;
}
int luna_archive_copy_at(struct zip *z, size_t index, FILE *out, luna_archive_probe probe)
{
  return index < z->count ? zip_to_file(z, &z->entries[index], out, NULL, probe) : -1;
}
struct apk_abis {
  bool arm64, arm32, armeabi;
};
static int zip_extract(struct zip *z, const char *root, bool overwrite, struct apk_abis *abis)
{
  if (mkdirs(root))
    return -1;
  struct extraction_progress progress = {.count = z->count};
  for (size_t i = 0; i < z->count; i++) {
    if (UINT64_MAX - progress.total < z->entries[i].size)
      return apk_error("archive expanded size is too large");
    progress.total += z->entries[i].size;
    const char *name = z->entries[i].name;
    if (abis && !abis->arm64 && !strncmp(name, "lib/", 4)) {
      abis->arm64 = !strncmp(name + 4, "arm64-v8a/", 10);
      abis->arm32 |= !strncmp(name + 4, "armeabi-v7a/", 12);
      abis->armeabi |= !strncmp(name + 4, "armeabi/", 8);
    }
  }
  luna_launcher_progress(overwrite ? "Extracting archive" : "Checking installed files", root, 0, progress.total);
  fprintf(stderr, "[apk] %s: %s (%.1f MiB, %zu files)\n",
          overwrite ? "Extracting" : "Checking cached files / restoring missing files",
          root, (double)progress.total / 1048576, progress.count);
  extraction_report(&progress, true);
  char path[APK_PATH];
  if (path_join(path, sizeof path, root, "")) return -1;
  const size_t base = strlen(path);
  const char *previous = "";
  for (size_t i = 0; i < z->count; i++) {
    if (luna_launcher_cancelled()) return apk_error("installation cancelled");
    const struct zip_entry *e = z->entries + i;
    progress.name = e->name;
    size_t length;
    const char *leaf = zip_safe_leaf(e->name, &length);
    if (!leaf || e->symlink)
      return apk_error("invalid archive path: %s", e->name);
    size_t prefix = (size_t)(leaf - e->name);
    if (length >= sizeof path - base) return apk_error("path too long");
    memcpy(path + base, e->name, length + 1);

    if (*leaf && !overwrite && exists(path)) {
      progress.bytes += e->size;
    } else {
      /* Only reuse parents we actually created or checked, never a cache hit. */
      if (strncmp(previous, e->name, prefix)) {
        char *slash = path + base + prefix - 1;
        *slash = 0;
        if (mkdirs(path)) return -1;
        *slash = '/';
        previous = e->name;
      }
      if (*leaf && zip_write_path(z, e, path, &progress)) return -1;
    }
    progress.files++;
    extraction_report(&progress, false);
  }
  progress.name = "done";
  extraction_report(&progress, true);
  return 0;
}
/* A growable NUL-terminated string.  Manifest metadata has no useful fixed
 * bound: Google Play services alone declares hundreds of components, and one
 * service carries dozens of actions.  A string never appended to reads as "". */
struct text {
  char *s;
  size_t n, cap;
};
static const char *text_get(const struct text *t) {
  return t->s ? t->s : "";
}
static char *text_take(struct text *t)
{
  if (!t->s) return strdup("");
  /* Cached rows can outlive the manifest. Release spare growth capacity. */
  char *s = realloc(t->s, t->n + 1);
  if (!s) s = t->s;
  *t = (struct text){0};
  return s;
}
static void text_free(struct text *t) {
  free(t->s);
  *t = (struct text){0};
}
static void text_reset(struct text *t) {
  t->n = 0;
  if (t->s) t->s[0] = 0;
}
static int text_reserve(struct text *t, size_t need)
{
  if (need <= t->cap) return 0;
  size_t cap = t->cap ? t->cap : 256;
  while (cap < need) cap = cap > SIZE_MAX / 2 ? need : cap * 2;
  char *grown = realloc(t->s, cap);
  if (!grown) return apk_error("manifest metadata: out of memory");
  t->s = grown;
  t->cap = cap;
  return 0;
}
static int text_append(struct text *t, const char *value, const char *separator)
{
  size_t sep = t->n ? strlen(separator) : 0, len = strlen(value);
  if (sep >= SIZE_MAX - t->n || len >= SIZE_MAX - t->n - sep ||
      text_reserve(t, t->n + sep + len + 1)) return -1;
  if (sep) memcpy(t->s + t->n, separator, sep);
  memcpy(t->s + t->n + sep, value, len + 1);
  t->n += sep + len;
  return 0;
}
/* Format directly into the unused tail. Retry only when the buffer grows. */
static int text_add_row(struct text *t, const char *separator, const char *format, ...)
{
  size_t sep = t->n ? strlen(separator) : 0;
  if (sep >= SIZE_MAX - t->n) return -1;
  size_t start = t->n + sep;
  if (text_reserve(t, start + 1)) return -1;
  for (;;) {
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(t->s + start, t->cap - start, format, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= SIZE_MAX - start) return -1;
    if ((size_t)n < t->cap - start) {
      if (sep) memcpy(t->s + t->n, separator, sep);
      t->n = start + n;
      return 0;
    }
    if (text_reserve(t, start + n + 1)) return -1;
  }
}

struct manifest {
  char version_name[256], version_code[32];
  char package[256], split[256], activity[512], application[512], application_process[512], activity_process[512];
  char orientation[32], theme[32], min_sdk[32], target_sdk[32], config_changes[32];
  char cleartext[8], network_security[32], back_invoked[8];
  struct text receivers, receiver_filters, services, activities, activity_filters;
  struct text providers, permissions, query_actions, query_packages;
  struct text libraries, service_metadata;
  /* What a launcher shows: the launcher activity's own, else the application's.
   * A resource id is kept as one, because its value may be in a split. */
  char label[256];
  uint32_t label_id, icon_id;
};
static void manifest_clear(struct manifest *m)
{
  text_free(&m->receivers);
  text_free(&m->services);
  text_free(&m->activities);
  text_free(&m->receiver_filters);
  text_free(&m->activity_filters);
  text_free(&m->providers);
  text_free(&m->permissions);
  text_free(&m->query_actions);
  text_free(&m->query_packages);
  text_free(&m->libraries);
  text_free(&m->service_metadata);
  memset(m, 0, sizeof *m);
}
static void manifest_free(struct manifest *m)
{
  if (m) manifest_clear(m);
  free(m);
}
enum { AXML_PAGE = 64 };
struct axml_page { char *strings[AXML_PAGE]; };
struct axml {
  const unsigned char *offsets, *data;
  size_t size, count;
  const char *bundle_text;
  struct axml_page **pages; /* UTF-16 only. UTF-8 strings borrow the validated payload. */
};
static void axml_free(struct axml *x)
{
  if (x->pages) {
    for (size_t i = 0; i * AXML_PAGE < x->count; ++i) {
      struct axml_page *page = x->pages[i];
      if (!page) continue;
      for (size_t j = 0; j < AXML_PAGE; ++j) free(page->strings[j]);
      free(page);
    }
    free(x->pages);
  }
  memset(x, 0, sizeof *x);
}
static bool axml_header(struct axml *x, const unsigned char *p, size_t n)
{
  if (n < 28) return false;
  size_t header = le16(p + 2), count = le32(p + 8), base = le32(p + 20);
  if (header < 28 || header > n || count > (n - header) / 4 || base > n) return false;
  *x = (struct axml){.offsets = p + header, .data = p + base, .size = n - base, .count = count};
  return true;
}
/* The caller checks the index against the parsed header. */
static const unsigned char *axml_payload(const struct axml *x, uint32_t index, bool utf8, uint32_t *len)
{
  const unsigned char *p = x->data;
  size_t n = x->size, at = le32(x->offsets + (size_t)index * 4);
  if (at > n) return NULL;
  if (utf8) {
    /* Skip the UTF-16 unit count, then read the UTF-8 byte count. */
    if (at >= n) return NULL;
    at += (p[at] & 0x80) ? 2 : 1;
    if (at >= n) return NULL;
    *len = p[at++];
    if (*len & 0x80) {
      if (at >= n) return NULL;
      *len = ((*len & 0x7f) << 8) | p[at++];
    }
    if (*len >= n - at || p[at + *len]) return NULL;
  } else {
    if (n - at < 2) return NULL;
    *len = le16(p + at);
    at += 2;
    if (*len & 0x8000) {
      if (n - at < 2) return NULL;
      *len = ((*len & 0x7fff) << 16) | le16(p + at);
      at += 2;
    }
    if (*len >= (n - at) / 2 || le16(p + at + (size_t)*len * 2)) return NULL;
  }
  return p + at;
}
static const char *axml_string(const struct axml *x, uint32_t i)
{
  if (i >= x->count) return "";
  if (x->bundle_text) return x->bundle_text + i;
  uint32_t len;
  if (!x->pages) return (const char *)axml_payload(x, i, true, &len);
  struct axml_page *page = x->pages[i / AXML_PAGE];
  if (!page) {
    page = calloc(1, sizeof *page);
    if (!page) return NULL;
    x->pages[i / AXML_PAGE] = page;
  }
  char **slot = &page->strings[i % AXML_PAGE];
  if (!*slot) {
    const unsigned char *data = axml_payload(x, i, false, &len);
    if (data) *slot = jcs_utf16le_string(data, (size_t)len * 2);
  }
  return *slot;
}
static int axml_cache_init(struct axml *x, bool utf8)
{
  if (!x->count || utf8) return 0;
  x->pages = calloc((x->count + AXML_PAGE - 1) / AXML_PAGE, sizeof *x->pages);
  return x->pages ? 0 : -1;
}
static int axml_pool(struct axml *x, const unsigned char *p, size_t n)
{
  axml_free(x);
  if (!axml_header(x, p, n) || x->count > 1000000) return -1;
  bool utf8 = (le32(p + 16) & 256) != 0;
  /* Reject malformed unused entries too, without decoding their contents. */
  uint32_t len;
  for (uint32_t i = 0; i < x->count; ++i)
    if (!axml_payload(x, i, utf8, &len)) return -1;
  return axml_cache_init(x, utf8);
}
static int copy_text(char *out, size_t cap, const char *value)
{
  size_t length = strlen(value);
  if (length >= cap) return apk_error("manifest value too long");
  memcpy(out, value, length + 1);
  return 0;
}
static int class_name(char *out, size_t cap, const char *pkg, const char *name)
{
  if (!*name) {
    *out = 0;
    return 0;
  }
  const char *dot = strchr(name, '.');
  int n = snprintf(out, cap, "%s%s%s", !dot || dot == name ? pkg : "", dot ? "" : ".", name);
  return n < 0 || (size_t)n >= cap ? -1 : 0;
}
struct attr {
  const char *key, *text;
  uint8_t type;
  uint32_t value;
};
static const struct attr *attribute(const struct attr *a, size_t n, const char *key)
{
  for (size_t i = 0; i < n; i++)
    if (!strcmp(a[i].key, key))
      return a + i;
  return NULL;
}
static const char *attr_text(const struct attr *a, size_t n, const char *key)
{
  const struct attr *v = attribute(a, n, key);
  return v ? v->text : "";
}
static int attr_number(char *out, size_t cap, const struct attr *a, size_t n, const char *key)
{
  const struct attr *v = attribute(a, n, key);
  if (!v) {
    *out = 0;
    return 0;
  }
  if (v->type == 3)
    return copy_text(out, cap, v->text);
  return snprintf(out, cap, "%" PRIu32, v->value) < 0 ? -1 : 0;
}
/* android:label or android:icon: a literal, or the id to look up later. */
static void attr_display(const struct attr *a, size_t n, const char *key, char *text, size_t cap, uint32_t *id)
{
  const struct attr *v = attribute(a, n, key);
  if (!v) return;
  *id = v->type == 1 ? v->value : 0;
  if (text) snprintf(text, cap, "%s", v->type == 3 ? v->text : "");
}
static bool package_valid(const char *s)
{
  if (!*s || strlen(s) > 255 || s[0] == '.' || s[strlen(s) -1] == '.')
    return false;
  for (const char *p = s; *p; p++)
    if (!(isalnum((unsigned char) * p) || *p == '_' || *p == '.') || (*p == '.' && p[1] == '.'))
      return false;
  return true;
}
/* Bundle manifests may retain textual booleans; their string-pool index
 * is not the boolean value. Compiled APK booleans use the typed value. */
static int attr_boolean(const struct attr *v)
{
  if (v->type == 3)
    return luna_streq(v->text, "true") || luna_streq(v->text, "1");
  return v->value != 0;
}
struct registered_value {
  uint8_t type;
  uint32_t data;
  int score;
};
/* How well a ResTable_config fits, or -1. Without a language this is the
 * default resource with the best supported SDK qualifier. With one, the
 * language counts first, then the density: the largest bitmap wins, and a
 * density-independent XML drawable is the last choice. */
static int resource_config_score(const unsigned char *config, unsigned size, unsigned sdk, const char *language)
{
  unsigned version = le16(config + 24);
  if (le16(config + 26) || version > sdk) return -1;
  for (unsigned k = 4; k < size; ++k) {
    if (k >= 24 && k < 28) continue;
    if (language && ((k >= 8 && k < 12) || k == 14 || k == 15)) continue;
    if (config[k]) return -1;
  }
  if (!language) return (int)version;
  int score = 0;
  if (config[8]) {
    if (config[8] != language[0] || config[9] != language[1]) return -1;
    score = 1;
    if (config[10]) {
      if (config[10] != language[2] || config[11] != language[3]) return -1;
      score = 2;
    }
  } else if (config[10]) return -1;
  unsigned density = le16(config + 14);
  density = density == 0xfffe ? 0 : !density || density == 0xffff ? 1 : density < 1000 ? density : 1000;
  return (score * 2000 + (int)density) * 100 + (int)version;
}
/* Registered service identities are nonlocalized configuration. Use the
 * default resource, with the best supported SDK qualifier. Resource aliases,
 * sparse/16-bit offsets and compact entries use the Android table formats. */
static bool registered_resource(const unsigned char *table, size_t size, uint32_t id,
                                unsigned sdk, const char *language, struct registered_value *out)
{
  int best = -1;
  for (size_t at = le16(table + 2); at + 8 <= size;) {
    const unsigned char *pkg = table + at;
    size_t length = le32(pkg + 4), header = le16(pkg + 2);
    if (length < header || header < 8 || length > size - at) return false;
    if (le16(pkg) == 0x200 && header >= 284 && le32(pkg + 8) == (id >> 24)) {
      unsigned type_offset = header >= 288 ? le32(pkg + 284) : 0;
      for (size_t pos = header; pos + 8 <= length;) {
        const unsigned char *type = pkg + pos;
        size_t n = le32(type + 4), h = le16(type + 2);
        if (h < 8 || n < h || n > length - pos) return false;
        if (le16(type) == 0x201 && h >= 48 && type[8] + type_offset == ((id >> 16) & 255)) {
          uint32_t count = le32(type + 12), start = le32(type + 16), config = le32(type + 20);
          if (config < 28 || config > h - 20 || start < h || start > n) return false;
          const int score = resource_config_score(type + 20, config, sdk, language);
          uint32_t index = id & 65535, offset = UINT32_MAX;
          if (score >= 0 && score >= best) {
            if (type[9] & 1) {
              if (count > (start - h) / 4) return false;
              for (uint32_t k = 0; k < count; ++k)
                if (le16(type + h + 4*k) == index) {
                  offset = (uint32_t)le16(type + h + 4*k + 2) * 4;
                  break;
                }
            } else if (index < count) {
              unsigned width = (type[9] & 2) ? 2 : 4;
              if (count > (start - h) / width) return false;
              offset = width == 2 ? le16(type + h + index*2) : le32(type + h + index*4);
              if (width == 2) offset = offset == 65535 ? UINT32_MAX : offset * 4;
            }
            if (offset != UINT32_MAX) {
              if (offset > n - start || n - start - offset < 8) return false;
              const unsigned char *entry = type + start + offset;
              size_t remaining = n - start - offset;
              uint16_t flags = le16(entry + 2), entry_size = le16(entry);
              if (!(flags & 1)) {
                if (flags & 8) {
                  out->type = flags >> 8;
                  out->data = le32(entry + 4);
                }
                else {
                  if (entry_size < 8 || entry_size > remaining || remaining - entry_size < 8) return false;
                  out->type = entry[entry_size + 3];
                  out->data = le32(entry + entry_size + 4);
                }
                best = out->score = score;
              }
            }
          }
        }
        pos += n;
      }
    }
    at += length;
  }
  return best >= 0;
}
/* The table owns UTF-8 strings. Decode referenced UTF-16 entries once,
 * and copy only results that must survive the resource table. */
struct manifest_resources {
  struct zip *zip;
  struct luna_view file;       /* tens of megabytes in a large app */
  const unsigned char *table;
  size_t size;
  struct axml pool;
  unsigned sdk;
  const char *language;        /* "jaJP": also localized and density variants; else NULL */
  bool attempted;
  uint32_t last_id;
  const char *last_string;
};
static void manifest_resources_free(struct manifest_resources *r)
{
  axml_free(&r->pool);
  luna_view_release(&r->file);
}
static bool manifest_resources_load(struct manifest_resources *r)
{
  if (r->attempted) return r->pool.data != NULL;
  r->attempted = true;
  if (!zip_entry_view(r->zip, zip_find(r->zip, "resources.arsc"), &r->file, 1, 512u*1024u*1024u)) return false;
  const unsigned char *table = r->table = r->file.data;
  r->size = r->file.size;
  if (r->size < 12 || le16(table) != 2 || le32(table + 4) < 12 || le32(table + 4) > r->size) return false;
  r->size = le32(table + 4);
  for (size_t at = le16(table + 2); at + 8 <= r->size;) {
    const unsigned char *p = table + at;
    size_t n = le32(p + 4), h = le16(p + 2);
    if (n < h || h < 8 || n > r->size - at) return false;
    if (le16(p) == 1) {
      struct axml pool;
      if (!axml_header(&pool, p, n) || axml_cache_init(&pool, le32(p + 16) & 256)) return false;
      r->pool = pool;
      return true;
    }
    at += n;
  }
  return false;
}
static bool manifest_resource_value(struct manifest_resources *r, uint32_t id, struct registered_value *out)
{
  if (!manifest_resources_load(r)) return false;
  for (unsigned depth = 0; depth < 32; ++depth) {
    if (!registered_resource(r->table, r->size, id, r->sdk, r->language, out)) return false;
    if (out->type != 1) return true;
    if (out->data == id) return false;
    id = out->data;
  }
  return false;
}
static const char *manifest_resource_string(struct manifest_resources *r, uint32_t id)
{
  if (r->last_string && r->last_id == id) return r->last_string;
  struct registered_value v;
  if (!manifest_resource_value(r, id, &v) || v.type != 3 || v.data >= r->pool.count) return NULL;
  r->last_id = id;
  r->last_string = axml_string(&r->pool, v.data);
  return r->last_string;
}
static bool manifest_string_attribute(const char *key)
{
  static const char *const names[]= {"name","process","permission","authorities",
                                     "targetActivity","parentActivityName","targetPackage","versionName"
                                    };
  for(size_t i=0; i<sizeof names/sizeof *names; ++i)if(!strcmp(key,names[i]))return true;
  return false;
}
/* <data> attributes are commonly @string references.  Resolve them like the
 * component identities above, but keep the numeric text when a reference
 * does not resolve (e.g. a framework string) instead of failing the whole
 * manifest parse. */
static bool manifest_data_attribute(const char *key)
{
  static const char *const names[]= {"scheme","host","port","path","pathPrefix","pathSuffix",
                                     "pathPattern","pathAdvancedPattern","mimeType"
                                    };
  for(size_t i=0; i<sizeof names/sizeof *names; ++i)if(!strcmp(key,names[i]))return true;
  return false;
}
static bool manifest_boolean_attribute(const char *key)
{
  static const char *const names[]= {"enabled","exported","directBootAware","grantUriPermissions",
                                     "multiprocess","debuggable","allowBackup","supportsRtl","usesCleartextTraffic",
                                     "enableOnBackInvokedCallback"
                                    };
  for(size_t i=0; i<sizeof names/sizeof *names; ++i)if(!strcmp(key,names[i]))return true;
  return false;
}
/* Return the fields after an exact component name, leaving the rows intact. */
static const char *component_fields(const char **cursor, char separator, const char *name)
{
  size_t len = strlen(name);
  while (*cursor) {
    const char *row = *cursor, *end = strchr(row, separator);
    *cursor = end ? end + 1 : NULL;
    if ((!end || (size_t)(end - row) > len) && !strncmp(row, name, len) && row[len] == '|')
      return row + len + 1;
  }
  return NULL;
}

static int alias_process(const struct manifest *m, const char *target, char *out, size_t cap)
{
  const char *rows = text_get(&m->activities), *fields;
  while ((fields = component_fields(&rows, '\n', target))) {
    if (*fields != '|') continue; /* Aliases cannot target other aliases. */
    const char *proc = fields + 1;
    for (int i = 0; i < 2; ++i) { /* enabled, exported */
      proc += strcspn(proc, "|\n");
      if (*proc != '|') return -1;
      ++proc;
    }
    size_t len = strcspn(proc, "|\n");
    if (len >= cap) return apk_error("manifest value too long");
    memcpy(out, proc, len);
    out[len] = 0;
    return 0;
  }
  return -1;
}

static int parse_manifest_events(const unsigned char *data, size_t size, struct manifest *m, struct axml x, struct manifest_resources *resources)
{
  manifest_clear(m);
  int result = -1, depth = 0, activity_depth = -1, provider_depth = -1, queries_depth = -1, intent_depth = -1;
  struct text provider = {0}, filter_actions = {0}, filter_categories = {0}, filter_specs = {0}, service_actions = {0}, receiver_actions = {0};
  char activity[512] = "", target[512] = "", orient[32] = "", theme[32] = "", app_theme[32] = "", changes[32] = "";
  char parent_activity[512] = "";
  bool main = false, launcher = false, activity_launch = false;
  int activity_enabled = 1, activity_exported = -1, filter_data = 0, filter_priority = 0;
  bool activity_filter = false;
  char activity_permission[512] = "", activity_launch_mode[16] = "";
  int receiver_depth = -1, enabled = 1, app_enabled = 1, exported = -1, boot = 0, app_boot = 0;
  bool receiver_filter = false;
  int service_depth = -1, service_enabled = 1, service_exported = -1, application_depth=-1;
  char service[512] = "", service_process[512] = "";
  char receiver[512] = "", permission[512] = "", process[512] = "";
  char app_permission[512] = "", app_process[512] = "";
  char provider_process[512] = "", activity_process[512] = "";
  int provider_enabled=1,provider_order=0,provider_grant=0,provider_multi=0;
  char activity_label[sizeof m->label] = "";
  uint32_t activity_label_id = 0, activity_icon = 0;
  for (size_t at = 0; at < size;) {
    if (size - at < 8)
      goto done;
    const unsigned char *p = data + at;
    uint16_t kind = le16(p), header = le16(p + 2);
    uint32_t len = le32(p + 4);
    if (len < 8 || header < 8||header>len || len > size - at)
      goto done;
    if (kind == 1) {
      if (axml_pool(&x, p, len))
        goto done;
    } else if (kind == 0x102) {
      if (len < 36 || header < 16)
        goto done;
      depth++;
      uint32_t name = le32(p + 20);
      if (name >= x.count)
        goto done;
      const char *tag = axml_string(&x, name);
      if (!tag) goto done;
      size_t start = 16 + le16(p + 24), stride = le16(p + 26), count = le16(p + 28);
      if (stride < 20 || count > 1024 || start > len || count > (len - start) / stride)
        goto done;
      struct attr a[1024];
      char numbers[1024][sizeof "4294967295"];
      for (size_t i = 0; i < count; i++) {
        const unsigned char *v = p + start + i * stride;
        uint32_t key = le32(v + 4), raw = le32(v + 8), value = le32(v + 16);
        uint8_t type = v[15];
        if (key >= x.count || le16(v + 12) < 8)
          goto done;
        a[i] = (struct attr) {
          axml_string(&x, key), "", type, value
        };
        if (type == 3) {
          if (value >= x.count)
            goto done;
          a[i].text = axml_string(&x, value);
        } else if (raw < x.count)
          a[i].text = axml_string(&x, raw);
        else {
          snprintf(numbers[i], sizeof numbers[i], "%" PRIu32, value);
          a[i].text = numbers[i];
        }
        if (!a[i].key || !a[i].text) goto done;
      }
      for(size_t i=0; resources && i<count; ++i) {
        if(a[i].type!=1)continue;
        if(manifest_string_attribute(a[i].key)) {
          a[i].text=manifest_resource_string(resources,a[i].value);
          if(!a[i].text)goto done;
        } else if(manifest_data_attribute(a[i].key)) {
          const char *resolved=manifest_resource_string(resources,a[i].value);
          if(resolved)a[i].text=resolved;
        } else if(manifest_boolean_attribute(a[i].key)) {
          struct registered_value value;
          if(!manifest_resource_value(resources,a[i].value,&value) || value.type<16 || value.type>31)goto done;
          a[i].type=value.type;
          a[i].value=value.data;
          snprintf(numbers[i],sizeof numbers[i],"%" PRIu32,value.data);
          a[i].text=numbers[i];
        }
      }
      if (luna_streq(tag, "manifest")) {
        if (copy_text(m->package, sizeof m->package, attr_text(a, count, "package")) || copy_text(m->split, sizeof m->split, attr_text(a, count, "split")))
          goto done;
        if (copy_text(m->version_name, sizeof m->version_name, attr_text(a,count,"versionName")) ||
            attr_number(m->version_code, sizeof m->version_code, a,count,"versionCode")) goto done;
      } else if (luna_streq(tag, "application")) {
        application_depth=depth;
        attr_display(a, count, "label", m->label, sizeof m->label, &m->label_id);
        attr_display(a, count, "icon", NULL, 0, &m->icon_id);
        if (class_name(m->application, sizeof m->application, m->package, attr_text(a, count, "name")) || attr_number(app_theme, sizeof app_theme, a, count, "theme"))
          goto done;
        const struct attr *v = attribute(a, count, "enabled");
        if (v) app_enabled = attr_boolean(v);
        v = attribute(a, count, "usesCleartextTraffic");
        if (v) snprintf(m->cleartext, sizeof m->cleartext, "%d", attr_boolean(v));
        v = attribute(a, count, "enableOnBackInvokedCallback");
        if (v) snprintf(m->back_invoked, sizeof m->back_invoked, "%d", attr_boolean(v));
        if (attr_number(m->network_security, sizeof m->network_security, a, count, "networkSecurityConfig")) goto done;
        v = attribute(a, count, "directBootAware");
        if (v) app_boot = attr_boolean(v);
        if (copy_text(app_permission, sizeof app_permission, attr_text(a, count, "permission")) ||
            copy_text(app_process, sizeof app_process, attr_text(a, count, "process"))) goto done;
        if (*app_process == ':') {
          int n=snprintf(m->application_process,sizeof m->application_process,"%s%s",m->package,app_process);
          if(n<0 || (size_t)n>=sizeof m->application_process)goto done;
        } else if(copy_text(m->application_process,sizeof m->application_process,*app_process ? app_process : m->package))goto done;
      } else if (luna_streq(tag, "receiver")) {
        if (class_name(receiver, sizeof receiver, m->package, attr_text(a, count, "name"))) goto done;
        const struct attr *v = attribute(a, count, "enabled");
        enabled = v ? attr_boolean(v) : 1;
        v = attribute(a, count, "exported");
        exported = v ? attr_boolean(v) : -1;
        v = attribute(a, count, "directBootAware");
        boot = v ? attr_boolean(v) : app_boot;
        v = attribute(a, count, "permission");
        if (copy_text(permission, sizeof permission, v ? v->text : app_permission)) goto done;
        v = attribute(a, count, "process");
        const char *proc = v && *v->text ? v->text : app_process;
        if (!*proc) proc = m->package;
        if (*proc == ':') {
          int n = snprintf(process, sizeof process, "%s%s", m->package, proc);
          if (n < 0 || (size_t)n >= sizeof process) goto done;
        } else if (copy_text(process, sizeof process, proc)) goto done;
        receiver_depth = depth;
        receiver_filter = false;
        text_reset(&receiver_actions);
      } else if (luna_streq(tag, "service")) {
        if (class_name(service, sizeof service, m->package, attr_text(a, count, "name"))) goto done;
        const struct attr *v = attribute(a, count, "enabled");
        service_enabled = v ? attr_boolean(v) : 1;
        v = attribute(a, count, "exported");
        service_exported = v ? attr_boolean(v) : -1;
        v = attribute(a, count, "process");
        const char *proc = v && *v->text ? v->text : app_process;
        if (!*proc) proc = m->package;
        if (*proc == ':') {
          int n = snprintf(service_process, sizeof service_process, "%s%s", m->package, proc);
          if (n < 0 || (size_t)n >= sizeof service_process) goto done;
        } else if (copy_text(service_process, sizeof service_process, proc)) goto done;
        text_reset(&service_actions);
        service_depth = depth;
      } else if (luna_streq(tag, "intent-filter") && receiver_depth >= 0) {
        receiver_filter = true;
        intent_depth = depth;
        const struct attr *priority = attribute(a,count,"priority");
        filter_priority=priority ? (int)strtol(priority->text,NULL,0) : 0;
        filter_data=0;
        text_reset(&filter_actions);
        text_reset(&filter_categories);
        text_reset(&filter_specs);
      } else if (luna_streq(tag, "activity") || luna_streq(tag, "activity-alias")) {
        const struct attr *pv=attribute(a,count,"process");
        const char *proc=pv && *pv->text ? pv->text : m->application_process;
        if(*proc==':') {
          int n=snprintf(activity_process,sizeof activity_process,"%s%s",m->package,proc);
          if(n<0 || (size_t)n>=sizeof activity_process)goto done;
        } else if(copy_text(activity_process,sizeof activity_process,proc))goto done;
        if (attr_number(changes, sizeof changes, a, count, "configChanges")) goto done;
        if (copy_text(activity, sizeof activity, attr_text(a, count, "name")) || copy_text(target, sizeof target, attr_text(a, count, "targetActivity")) || attr_number(orient, sizeof orient, a, count, "screenOrientation") || attr_number(theme, sizeof theme, a, count, "theme") ||
            class_name(parent_activity, sizeof parent_activity, m->package, attr_text(a, count, "parentActivityName")))
          goto done;
        const struct attr *av = attribute(a, count, "enabled");
        activity_enabled = app_enabled && (!av || attr_boolean(av));
        av = attribute(a, count, "exported");
        activity_exported = av ? attr_boolean(av) : -1;
        if (attr_number(activity_launch_mode, sizeof activity_launch_mode, a, count, "launchMode")) goto done;
        av = attribute(a, count, "permission");
        if (copy_text(activity_permission, sizeof activity_permission,
                      av ? av->text : luna_streq(tag, "activity-alias") ? "" : app_permission)) goto done;
        *activity_label = 0;
        activity_label_id = activity_icon = 0;
        attr_display(a, count, "label", activity_label, sizeof activity_label, &activity_label_id);
        attr_display(a, count, "icon", NULL, 0, &activity_icon);
        activity_filter = false;
        activity_depth = depth;
        activity_launch = false;
      } else if (luna_streq(tag, "intent-filter") && activity_depth >= 0) {
        activity_filter = true;
        intent_depth = depth;
        main = launcher = false;
        const struct attr *priority = attribute(a, count, "priority");
        filter_priority = priority ? (int)strtol(priority->text, NULL, 0) : 0;
        filter_data = 0;
        text_reset(&filter_actions);
        text_reset(&filter_categories);
        text_reset(&filter_specs);
      } else if (luna_streq(tag, "action")) {
        const char *v = attr_text(a, count, "name");
        if (queries_depth >= 0 && text_append(&m->query_actions, v, ","))
          goto done;
        if (service_depth >= 0 && text_append(&service_actions, v, ","))
          goto done;
        if (receiver_depth >= 0 && text_append(&receiver_actions, v, ","))
          goto done;
        if (intent_depth >= 0 && text_append(&filter_actions, v, ",")) goto done;
        if (intent_depth >= 0 && luna_streq(v, "android.intent.action.MAIN"))
          main = true;
      } else if (luna_streq(tag, "category") && intent_depth >= 0) {
        const char *v = attr_text(a, count, "name");
        if (text_append(&filter_categories, v, ",")) goto done;
        if (luna_streq(v, "android.intent.category.LAUNCHER")) launcher = true;
      } else if (luna_streq(tag, "data") && intent_depth >= 0) {
        filter_data = 1;
        /* One <data> element: its attributes as "key=value,..." with the
         * separators percent-escaped; elements are joined by ';'. */
        static const char *const keys[] = { "scheme", "host", "port", "path", "pathPrefix", "pathSuffix",
                                            "pathPattern", "pathAdvancedPattern", "mimeType"
                                          };
        const char *separator = ";";
        for (size_t k = 0; k < sizeof keys / sizeof keys[0]; k++) {
          const struct attr *v = attribute(a, count, keys[k]);
          if (!v) continue;
          char item[1024], *w = item;
          w += snprintf(w, sizeof item, "%s=", keys[k]);
          for (const char *c = v->text; *c && (size_t)(w - item) + 4 < sizeof item; c++) {
            if (*c == '%' || *c == ',' || *c == ';' || *c == '|' || *c == '\n' || *c == '=')
              w += snprintf(w, 4, "%%%02X", (unsigned char)*c);
            else
              *w++ = *c;
          }
          *w = 0;
          if (text_append(&filter_specs, item, separator)) goto done;
          separator = ",";
        }
      } else if (luna_streq(tag, "queries"))
        queries_depth = depth;
      else if (luna_streq(tag, "package") && queries_depth >= 0) {
        if (text_append(&m->query_packages, attr_text(a, count, "name"), ","))
          goto done;
      } else if (luna_streq(tag, "provider") && queries_depth < 0) {
        /* A <provider> inside <queries> only declares visibility of another
         * app's provider (by authority); it is not a component of this one. */
        const struct attr *pv=attribute(a,count,"process");
        const char *proc=pv && *pv->text ? pv->text : m->application_process;
        if(*proc==':') {
          int n=snprintf(provider_process,sizeof provider_process,"%s%s",m->package,proc);
          if(n<0 || (size_t)n>=sizeof provider_process)goto done;
        } else if(copy_text(provider_process,sizeof provider_process,proc))goto done;
        pv=attribute(a,count,"enabled");
        provider_enabled=app_enabled && (!pv || attr_boolean(pv));
        pv=attribute(a,count,"grantUriPermissions");
        provider_grant=pv && attr_boolean(pv);
        pv=attribute(a,count,"multiprocess");
        provider_multi=pv && attr_boolean(pv);
        pv=attribute(a,count,"initOrder");
        provider_order=pv ? (int32_t)(pv->type==3 ? strtol(pv->text,NULL,10) : pv->value) : 0;
        char qualified[512];
        if (class_name(qualified, sizeof qualified, m->package, attr_text(a, count, "name")))
          goto done;
        text_reset(&provider);
        if (text_add_row(&provider, "", "%s|%s|", qualified, attr_text(a, count, "authorities")))
          goto done;
        provider_depth = depth;
      } else if (luna_streq(tag, "meta-data") && service_depth >= 0) {
        const struct attr *v = attribute(a, count, "resource");
        if (v && text_add_row(&m->service_metadata, "\n", "%s|%s|%" PRIu32,
                              service, attr_text(a, count, "name"), v->value)) goto done;
      } else if (luna_streq(tag, "meta-data") && provider_depth >= 0) {
        const struct attr *v = attribute(a, count, "resource");
        if (!v)
          v = attribute(a, count, "value");
        if (v) {
          const size_t l = provider.n;
          if (l && provider.s[l - 1] != '|' && text_append(&provider, ",", ""))
            goto done;
          if (text_add_row(&provider, "", "%s~%s", attr_text(a, count, "name"), v->text))
            goto done;
        }
      } else if (luna_streq(tag, "uses-permission")) {
        if (text_append(&m->permissions, attr_text(a, count, "name"), ","))
          goto done;
      } else if (luna_streq(tag, "uses-library") && application_depth>=0 && depth==application_depth+1) {
        const char *name=attr_text(a,count,"name");
        if(!*name || strchr(name,'\n') || strchr(name,'\r') || text_append(&m->libraries,name,"\n"))goto done;
      } else if (luna_streq(tag, "uses-sdk")) {
        if (attr_number(m->min_sdk, sizeof m->min_sdk, a, count, "minSdkVersion") || attr_number(m->target_sdk, sizeof m->target_sdk, a, count, "targetSdkVersion"))
          goto done;
      }
    } else if (kind == 0x103) {
      if(depth==application_depth)application_depth=-1;
      if (len < 24 || depth <= 0)
        goto done;
      if (depth == intent_depth) {
        char component[512];
        if (class_name(component, sizeof component, m->package, receiver_depth>=0 ? receiver : activity)) goto done;
        if (text_add_row(receiver_depth>=0 ? &m->receiver_filters : &m->activity_filters, "\n", "%s|%s|%s|%d|%d|%s", component,
                         text_get(&filter_actions), text_get(&filter_categories), filter_data, filter_priority,
                         text_get(&filter_specs)))
          goto done;
        if(receiver_depth<0)activity_launch |= main && launcher && !filter_data;
        intent_depth = -1;
      }
      if (depth == activity_depth) {
        char component[512], target_class[512] = "";
        if (class_name(component, sizeof component, m->package, activity) ||
            (*target && class_name(target_class, sizeof target_class, m->package, target))) goto done;
        if (*target_class && alias_process(m, target_class, activity_process, sizeof activity_process))
          goto done;
        if (text_add_row(&m->activities, "\n", "%s|%s|%d|%d|%s|%s|%s|%s", component, target_class, activity_enabled,
                         activity_exported < 0 ? activity_filter : activity_exported, activity_process,
                         *activity_launch_mode ? activity_launch_mode : "0", activity_permission,
                         parent_activity))
          goto done;
        if (activity_launch && activity_enabled && !*m->activity) {
          if (*activity_label || activity_label_id) {
            snprintf(m->label, sizeof m->label, "%s", activity_label);
            m->label_id = activity_label_id;
          }
          if (activity_icon) m->icon_id = activity_icon;
          if (copy_text(m->config_changes, sizeof m->config_changes, changes) ||
              copy_text(m->activity_process,sizeof m->activity_process,activity_process)) goto done;
          if (class_name(m->activity, sizeof m->activity, m->package, *target ? target : activity) || copy_text(m->orientation, sizeof m->orientation, orient) || copy_text(m->theme, sizeof m->theme, *theme ? theme : app_theme))
            goto done;
        }
        activity_depth = -1;
      }
      if (depth == receiver_depth) {
        if (text_add_row(&m->receivers, ";", "%s|%d|%d|%d|%d|%s|%s|%s", receiver,
                         enabled, app_enabled, exported < 0 ? receiver_filter : exported,
                         boot, permission, process, text_get(&receiver_actions)))
          goto done;
        receiver_depth = -1;
      }
      if (depth == service_depth) {
        if (text_add_row(&m->services, ";", "%s|%d|%d|%s|%s", service, service_enabled && app_enabled,
                         service_exported, text_get(&service_actions), service_process))
          goto done;
        service_depth = -1;
      }
      if (depth == provider_depth) {
        if(text_add_row(&provider,"","|%s|%d|%d|%d|%d",provider_process,
                        provider_enabled,provider_order,provider_grant,provider_multi))goto done;
        if(!m->providers.n && text_append(&m->providers,"!2\n",""))goto done;
        if (text_append(&m->providers, text_get(&provider),
                        !strcmp(text_get(&m->providers),"!2\n") ? "" : "\n"))goto done;
        provider_depth = -1;
      }
      if (depth == queries_depth)
        queries_depth = -1;
      depth--;
    }
    at += len;
  }
  if (!depth && package_valid(m->package))
    result = 0;
done:
  text_free(&provider);
  text_free(&filter_actions);
  text_free(&filter_categories);
  text_free(&filter_specs);
  text_free(&service_actions);
  text_free(&receiver_actions);
  axml_free(&x);
  return result ? apk_error("invalid Android manifest") : 0;
}
/* App Bundle manifests use the XmlNode protobuf rather than APK AXML.
 * Translate element events into the same bounded parser used for APKs. */
struct pb {
  const unsigned char *p;
  size_t n;
};
struct pb_field {
  unsigned number, wire;
  uint64_t value;
  struct pb bytes;
};
static int pb_varint(struct pb *p, uint64_t *v)
{
  *v = 0;
  for (unsigned shift = 0; shift < 70; shift += 7) {
    if (!p->n) return -1;
    unsigned c = *p->p++;
    p->n--;
    if (shift == 63 && c > 1) return -1;
    *v |= (uint64_t)(c & 127) << shift;
    if (!(c & 128)) return 0;
  }
  return -1;
}
static int pb_next(struct pb *p, struct pb_field *f)
{
  uint64_t key, len;
  memset(f, 0, sizeof *f);
  if (pb_varint(p, &key) || !(key >> 3) || key >> 3 > 0x1fffffff) return -1;
  f->number = key >> 3;
  f->wire = key & 7;
  if (f->wire == 0) return pb_varint(p, &f->value);
  if (f->wire == 2) {
    if (pb_varint(p, &len) || len > p->n) return -1;
  } else if (f->wire == 1) len = 8;
  else if (f->wire == 5) len = 4;
  else return -1;
  if (len > p->n) return -1;
  f->bytes = (struct pb) {
    p->p, (size_t)len
  };
  p->p += len;
  p->n -= len;
  return 0;
}
struct bundle_xml {
  struct text strings, events;
  size_t count;
};
static int bundle_string(struct bundle_xml *b, struct pb p, uint32_t *index)
{
  struct text *t = &b->strings;
  if (b->count >= 65535 || p.n >= APK_MAX_MANIFEST - t->n ||
      memchr(p.p, 0, p.n) || text_reserve(t, t->n + p.n + 1)) return -1;
  *index = (uint32_t)t->n;
  memcpy(t->s + t->n, p.p, p.n);
  t->n += p.n;
  t->s[t->n++] = 0;
  ++b->count;
  return 0;
}
static void put32(unsigned char *p, uint32_t v)
{
  for (unsigned i = 0; i < 4; i++) p[i] = v >> (8 * i);
}
/* Append a zeroed record. Growth can move earlier records. */
static unsigned char *bundle_event(struct bundle_xml *b, size_t n)
{
  struct text *t = &b->events;
  if (n > APK_MAX_MANIFEST - t->n || text_reserve(t, t->n + n)) return NULL;
  unsigned char *record = (unsigned char *)t->s + t->n;
  memset(record, 0, n);
  t->n += n;
  return record;
}
static int bundle_attribute(struct bundle_xml *b, struct pb attr)
{
  struct pb key = {0}, text = {(const unsigned char *)"", 0}, item = {0};
  while (attr.n) {
    struct pb_field a;
    if (pb_next(&attr, &a)) return -1;
    if (a.wire != 2) continue;
    if (a.number == 2) key = a.bytes;
    if (a.number == 3) text = a.bytes;
    if (a.number == 6) item = a.bytes;
  }
  if (!key.p) return -1;
  uint32_t ki, vi;
  if (bundle_string(b, key, &ki) || bundle_string(b, text, &vi)) return -1;
  unsigned char *a = bundle_event(b, 20);
  if (!a) return -1;
  put32(a, UINT32_MAX);
  put32(a + 4, ki);
  put32(a + 8, vi);
  a[12] = 8;
  a[15] = 3;
  put32(a + 16, vi);
  /* Compiled references and enum/integer primitives override raw text. */
  while (item.n) {
    struct pb_field v;
    if (pb_next(&item, &v)) return -1;
    if (v.wire != 2 || (v.number != 1 && v.number != 7)) continue;
    struct pb value = v.bytes;
    while (value.n) {
      struct pb_field number;
      if (pb_next(&value, &number)) return -1;
      if (number.wire == 0 && ((v.number == 1 && number.number == 2) ||
                               (v.number == 7 && (number.number == 6 || number.number == 7 || number.number == 8)))) {
        a[15] = v.number == 1 ? 1 : 0x10;
        put32(a + 16, (uint32_t)number.value);
      }
    }
  }
  return 0;
}
static int bundle_node(struct bundle_xml *b, struct pb node, unsigned depth)
{
  if (depth > 128) return -1;
  struct pb_field f;
  struct pb element = {0};
  while (node.n) {
    if (pb_next(&node, &f)) return -1;
    if (f.number == 1 && f.wire == 2) element = f.bytes;
  }
  if (!element.p) return 0; /* Text and source positions. */
  struct pb scan = element, children = {0};
  uint32_t name = UINT32_MAX;
  size_t offset = b->events.n;
  if (!bundle_event(b, 36)) return -1;
  size_t count = 0;
  while (scan.n) {
    struct pb field = scan;
    if (pb_next(&scan, &f)) return -1;
    if (f.number == 3 && f.wire == 2) {
      if (bundle_string(b, f.bytes, &name)) return -1;
    } else if (f.number == 4 && f.wire == 2) {
      if (count >= 1024 || bundle_attribute(b, f.bytes)) return -1;
      ++count;
    } else if (f.number == 5 && f.wire == 2 && !children.p) {
      children = field;
    }
  }
  if (name == UINT32_MAX) return -1;
  unsigned char *start = (unsigned char *)b->events.s + offset;
  put32(start, 0x00100102); /* RES_XML_START_ELEMENT_TYPE, 16-byte header */
  put32(start + 4, b->events.n - offset);
  put32(start + 20, name);
  start[24] = start[26] = 20;
  start[28] = count;
  start[29] = count >> 8;
  /* Children may precede attributes. Replay only from the first child. */
  while (children.n) {
    if (pb_next(&children, &f)) return -1;
    if (f.number == 5 && f.wire == 2 && bundle_node(b, f.bytes, depth + 1)) return -1;
  }
  unsigned char *end = bundle_event(b, 24);
  if (!end) return -1;
  put32(end, 0x00100103); /* RES_XML_END_ELEMENT_TYPE, 16-byte header */
  put32(end + 4, 24);
  put32(end + 20, name);
  return 0;
}
static int parse_binary_manifest(const unsigned char *data, size_t size, struct manifest *m, struct manifest_resources *resources)
{
  if (size < 8 || le32(data) != 0x00080003 || le32(data + 4) < 8 || le32(data + 4) > size)
    return apk_error("APK needs a binary AndroidManifest.xml");
  return parse_manifest_events(data + 8, le32(data + 4) - 8, m, (struct axml){0}, resources);
}
static int __attribute__((unused)) parse_manifest(const unsigned char *data,size_t size,struct manifest *m)
{
  return parse_binary_manifest(data,size,m,NULL);
}
static int parse_bundle_manifest(const unsigned char *data, size_t size, struct manifest *m)
{
  struct bundle_xml b = {0};
  int r = bundle_node(&b, (struct pb) {
    data, size
  }, 0);
  if (!r) {
    struct axml x = {.bundle_text = b.strings.s, .count = b.strings.n};
    r = parse_manifest_events((unsigned char *)b.events.s, b.events.n, m, x, NULL);
  } else apk_error("invalid Bundle manifest");
  text_free(&b.strings);
  text_free(&b.events);
  return r;
}
static int manifest_read(struct manifest_resources *resources, struct manifest *m)
{
  struct zip *z = resources->zip;
  size_t n = 0;
  unsigned char *data = zip_entry_memory(z, z->manifest, &n, APK_MAX_MANIFEST);
  bool bundle = !data && z->bundle_config;
  if (bundle) data = zip_entry_memory(z, z->bundle_manifest, &n, APK_MAX_MANIFEST);
  if (!data)
    return apk_error("missing APK manifest");
  int r = bundle ? parse_bundle_manifest(data, n, m) : parse_binary_manifest(data, n, m, resources);
  free(data);
  return r;
}

static int manifest_zip(struct zip *z, struct manifest *m)
{
  struct manifest_resources resources = {.zip = z, .sdk = (unsigned)lunaria_sdk_int()};
  int result = manifest_read(&resources, m);
  manifest_resources_free(&resources);
  return result;
}

static int manifest_path(const char *path, struct manifest *m)
{
  struct zip zip;
  struct zip_listing list = {.manifest_only = true};
  if (zip_open_range(&zip, path, 0, 0, &list)) return -1;
  int result = manifest_zip(&zip, m);
  zip_close(&zip);
  return result;
}

int luna_apk_package_version(const char *apk, const char *package, int *code,
                             char *name, size_t cap, int *min_sdk, int *target_sdk)
{
  struct manifest *m = calloc(1, sizeof *m);
  int result = -1;
  if (!apk || !package || !code || !name || !cap || !min_sdk || !target_sdk || !m ||
      manifest_path(apk, m) || strcmp(package,m->package)) goto done;
  char *end = NULL;
  errno = 0;
  unsigned long long value = *m->version_code ? strtoull(m->version_code,&end,10) : 0;
  if (errno || value > UINT32_MAX || (end && *end) || copy_text(name,cap,m->version_name)) goto done;
  *code = (int32_t)(uint32_t)value;
  *min_sdk = *m->min_sdk ? atoi(m->min_sdk) : 1;
  *target_sdk = *m->target_sdk ? atoi(m->target_sdk) : *min_sdk;
  result = 1;
done:
  manifest_free(m);
  return result;
}
/* MPL-2.0. RegisteredServicesCache metadata from installed, unmodified APKs.
 * Included by apk.c so ZIP, binary XML and string-pool readers are shared. */

static char *registered_xml_attribute(const unsigned char *xml, size_t size, const char *attribute,
                                      struct manifest_resources *resources)
{
  struct axml pool = {0};
  char *result = NULL;
  if (size < 8 || le16(xml) != 3 || le32(xml + 4) > size) return NULL;
  size = le32(xml + 4);
  for (size_t at = le16(xml + 2); at + 8 <= size;) {
    const unsigned char *p = xml + at;
    size_t n = le32(p + 4), h = le16(p + 2);
    if (n < h || h < 8 || n > size - at) break;
    if (le16(p) == 1 && axml_pool(&pool, p, n)) break;
    if (le16(p) == 0x102) {
      if (n < 36 || h < 16) break;
      size_t start = 16 + le16(p + 24), stride = le16(p + 26), count = le16(p + 28);
      if (start > n || stride < 20 || count > (n - start) / stride) break;
      for (size_t i = 0; i < count; ++i) {
        const unsigned char *a = p + start + i*stride;
        const char *key = axml_string(&pool, le32(a + 4));
        if (!key) break;
        if (strcmp(key, attribute)) continue;
        uint32_t value = le32(a + 16);
        const char *text = NULL;
        if (a[15] == 3 && value < pool.count) text = axml_string(&pool, value);
        else if (a[15] == 1) text = manifest_resource_string(resources, value);
        if (text) result = strdup(text);
        break;
      }
      break; /* Registered service attributes belong to the document root. */
    }
    at += n;
  }
  axml_free(&pool);
  return result;
}
static bool registered_service_enabled(const struct manifest *m, const char *component, const char *action)
{
  const char *rows = text_get(&m->services), *fields;
  size_t len = strlen(action);
  while ((fields = component_fields(&rows, ';', component))) {
    if (*fields != '1' || fields[1] != '|') continue;
    const char *item = fields + 2;
    item += strcspn(item, "|;"); /* exported */
    if (*item != '|') continue;
    do {
      ++item;
      size_t n = strcspn(item, ",|;");
      if (n == len && !memcmp(item, action, n)) return true;
      item += n;
    } while (*item == ',');
  }
  return false;
}
struct registered_entry {
  struct registered_entry *next;
  char *name, *value;
};
struct registered_cache {
  struct registered_cache *next;
  char *path, *action, *metadata, *attribute;
  int64_t size;
  luna_file_time modified;
  bool loaded;
  unsigned sdk;
  struct registered_entry *entries;
};
/* Per-VM state of this module (see luna_vm.h). */
struct apk_vm_state {
  pthread_mutex_t registered_lock;
  struct registered_cache *registered_caches;
  pthread_mutex_t component_manifest_lock;
  struct component_manifest_cache *component_manifests;
  int google_sign_in_lock, package_lock;
  atomic_bool google_window_open;
};
static void apk_vm_init(void *p)
{
  struct apk_vm_state *s = p;
  (void)s;
  { static pthread_mutex_t tmp_registered_lock = PTHREAD_MUTEX_INITIALIZER; memcpy(&s->registered_lock, &tmp_registered_lock, sizeof tmp_registered_lock); }
  { static pthread_mutex_t tmp_component_manifest_lock = PTHREAD_MUTEX_INITIALIZER; memcpy(&s->component_manifest_lock, &tmp_component_manifest_lock, sizeof tmp_component_manifest_lock); }
  { static int tmp_google_sign_in_lock = -1; memcpy(&s->google_sign_in_lock, &tmp_google_sign_in_lock, sizeof tmp_google_sign_in_lock); }
  s->package_lock = -1;
}
static inline struct apk_vm_state *apk_vmst(void)
{
  return luna_vm_module(LUNA_VM_APK, sizeof(struct apk_vm_state), apk_vm_init);
}
#define registered_lock (apk_vmst()->registered_lock)
#define registered_caches (apk_vmst()->registered_caches)
#define component_manifest_lock (apk_vmst()->component_manifest_lock)
#define component_manifests (apk_vmst()->component_manifests)
#define google_sign_in_lock (apk_vmst()->google_sign_in_lock)
#define google_window_open (apk_vmst()->google_window_open)
#define package_lock (apk_vmst()->package_lock)
static void registered_entries_free(struct registered_entry *e)
{
  while (e) {
    struct registered_entry *next = e->next;
    free(e->name);
    free(e->value);
    free(e);
    e = next;
  }
}
static int registered_load(struct registered_cache *cache)
{
  struct zip zip = {0};
  struct manifest *manifest = calloc(1, sizeof *manifest);
  struct zip_listing list = {.manifest_only = true};
  struct manifest_resources resources = {.zip = &zip, .sdk = (unsigned)lunaria_sdk_int()};
  int status = -1;
  const char *stage = "manifest";
  if (!manifest || zip_open_range(&zip, cache->path, 0, 0, &list) ||
      manifest_read(&resources, manifest)) goto done;
  stage = "resource table";
  if (!manifest->service_metadata.n) {
    status = 0;
    goto done;
  }
  if (!manifest_resources_load(&resources)) goto done;
  /* Service queries may target a different SDK than the running app. */
  resources.sdk = cache->sdk;
  resources.last_string = NULL;
  char *scan = manifest->service_metadata.s, *row;
  zip_clear_index(&zip);
  while ((row = luna_strsep(&scan, "\n"))) {
    char *name = luna_strsep(&row, "|"), *key = luna_strsep(&row, "|");
    if (!name || !key || !row || strcmp(key, cache->metadata) ||
        !registered_service_enabled(manifest, name, cache->action)) continue;
    uint32_t id = (uint32_t)strtoul(row, NULL, 10);
    const char *path = manifest_resource_string(&resources, id);
    if (getenv("LUNARIA_TRACE_REGISTERED")) fprintf(stderr,"[registered] %s resource %08x -> %s\n",name,id,path ? path : "(absent)");
    if (!path) continue;
    /* For a single lookup retain only the matching record. If more rows
     * follow, index the directory once for all remaining lookups. */
    if (!zip.entries) {
      list = (struct zip_listing){.wanted = path};
      if (zip_index(&zip, cache->path, scan ? NULL : &list)) goto done;
    }
    const struct zip_entry *entry_xml = zip.entries ? zip_find(&zip, path) : &list.match;
    if (!entry_xml || !entry_xml->name) continue;
    size_t xml_size = 0;
    unsigned char *xml = zip_entry_memory(&zip, entry_xml, &xml_size, APK_MAX_MANIFEST);
    char *value = xml ? registered_xml_attribute(xml, xml_size, cache->attribute, &resources) : NULL;
    free(xml);
    if (!value) continue;
    struct registered_entry *entry = calloc(1, sizeof *entry);
    if (!entry) {
      free(value);
      goto done;
    }
    entry->name = strdup(name);
    entry->value = value;
    if (!entry->name) {
      free(value);
      free(entry);
      goto done;
    }
    entry->next = cache->entries;
    cache->entries = entry;
  }
  status = 0;
done:
  if (status && getenv("LUNARIA_TRACE_REGISTERED")) fprintf(stderr,"[registered] %s: cannot read %s\n",cache->path,stage);
  if (status) {
    registered_entries_free(cache->entries);
    cache->entries = NULL;
  }
  manifest_resources_free(&resources);
  manifest_free(manifest);
  zip_close(&zip);
  return status;
}
struct component_manifest_cache {
  struct component_manifest_cache *next;
  char *path, *package, *activities, *filters, *providers;
  uint64_t device, inode;
  int64_t size;
  luna_file_time modified;
  unsigned sdk;
  bool loaded, valid;
};
static int component_manifest(const char *apk, const char *package,
                              char **activities, char **filters, char **providers)
{
  luna_file_info info;
  if (activities) *activities=NULL;
  if (filters) *filters=NULL;
  if (providers) *providers=NULL;
  if (!apk || !package ||
      luna_file_infoat(LUNA_AT_FDCWD,apk,&info,0)) return -1;
  unsigned sdk=(unsigned)lunaria_sdk_int();
  int result=-1;
  pthread_mutex_lock(&component_manifest_lock);
  struct component_manifest_cache *cache=component_manifests;
  while (cache && strcmp(cache->path,apk)) cache=cache->next;
  if (!cache) {
    cache=calloc(1,sizeof *cache);
    if (!cache) goto done;
    cache->path=strdup(apk);
    if (!cache->path) { free(cache); goto done; }
    cache->next=component_manifests;
    component_manifests=cache;
  }
  if (!cache->loaded || cache->device!=info.device || cache->inode!=info.inode ||
      cache->size!=info.size || cache->modified.seconds!=info.modified.seconds ||
      cache->modified.nanoseconds!=info.modified.nanoseconds || cache->sdk!=sdk) {
    struct manifest *manifest=calloc(1,sizeof *manifest);
    if (!manifest) goto done;
    bool ok=!manifest_path(apk, manifest);
    char *name=ok ? strdup(manifest->package) : NULL;
    char *rows=ok ? text_take(&manifest->activities) : NULL;
    char *matches=ok ? text_take(&manifest->activity_filters) : NULL;
    char *provider_rows=ok ? text_take(&manifest->providers) : NULL;
    manifest_free(manifest);
    cache->device=info.device; cache->inode=info.inode; cache->size=info.size;
    cache->modified=info.modified; cache->sdk=sdk;
    cache->valid=false;
    cache->loaded=!ok;
    if (!name || !rows || !matches || !provider_rows) {
      free(name); free(rows); free(matches); free(provider_rows);
      goto done;
    }
    free(cache->package); free(cache->activities); free(cache->filters); free(cache->providers);
    cache->package=name; cache->activities=rows; cache->filters=matches;
    cache->providers=provider_rows;
    cache->loaded=cache->valid=true;
  }
  if (!cache->valid || strcmp(cache->package,package)) goto done;
  if (activities) *activities=strdup(cache->activities);
  if (filters) *filters=strdup(cache->filters);
  if (providers) *providers=strdup(cache->providers);
  if ((activities && !*activities) || (filters && !*filters) ||
      (providers && !*providers)) {
    if (activities) { free(*activities); *activities=NULL; }
    if (filters) { free(*filters); *filters=NULL; }
    if (providers) { free(*providers); *providers=NULL; }
  } else result=0;
done:
  pthread_mutex_unlock(&component_manifest_lock);
  return result;
}

int luna_apk_activity_manifest(const char *apk, const char *package,
                               char **activities, char **filters)
{
  if (!activities) return -1;
  return component_manifest(apk, package, activities, filters, NULL);
}

int luna_apk_provider_manifest(const char *apk, const char *package, char **providers)
{
  if (!providers) return -1;
  return component_manifest(apk, package, NULL, NULL, providers);
}

int luna_apk_service_manifest(const char *apk, char **services, char **providers, char *process, size_t cap)
{
  struct manifest *manifest = calloc(1, sizeof *manifest);
  int result = -1;
  if (services) *services = NULL;
  if (providers) *providers = NULL;
  if (!apk || !services || !process || !cap || !manifest) goto done;
  if (manifest_path(apk, manifest)) goto done;
  if (copy_text(process, cap, manifest->application_process)) goto done;
  *services = text_take(&manifest->services);
  if (providers) *providers = text_take(&manifest->providers);
  if (*services && (!providers || *providers)) result = 0;
  else {
    free(*services);
    *services = NULL;
    if(providers) {
      free(*providers);
      *providers=NULL;
    }
  }
done:
  manifest_free(manifest);
  return result;
}

/* System registered-service lookup, independent of the calling application's
 * package visibility. Non-exported authenticators can be bound by system UID. */
int luna_apk_find_registered_service(const char *apk, const char *action, const char *metadata,
                                     const char *attribute, const char *value, unsigned sdk,
                                     char *component, size_t cap)
{
  luna_file_info info;
  if (!apk || !action || !metadata || !attribute || !value || !component || !cap ||
      luna_file_infoat(LUNA_AT_FDCWD, apk, &info, 0)) return -1;
  pthread_mutex_lock(&registered_lock);
  struct registered_cache *cache = registered_caches;
  while (cache && (strcmp(cache->path, apk) || strcmp(cache->action, action) ||
                   strcmp(cache->metadata, metadata) || strcmp(cache->attribute, attribute))) cache = cache->next;
  int result = -1;
  if (!cache) {
    cache = calloc(1, sizeof *cache);
    if (!cache) goto done;
    cache->path = strdup(apk);
    cache->action = strdup(action);
    cache->metadata = strdup(metadata);
    cache->attribute = strdup(attribute);
    if (!cache->path || !cache->action || !cache->metadata || !cache->attribute) {
      free(cache->path);
      free(cache->action);
      free(cache->metadata);
      free(cache->attribute);
      free(cache);
      goto done;
    }
    cache->next = registered_caches;
    registered_caches = cache;

  }
  if (!cache->loaded || cache->size != info.size ||
      cache->modified.seconds != info.modified.seconds || cache->modified.nanoseconds != info.modified.nanoseconds || cache->sdk != sdk) {
    registered_entries_free(cache->entries);
    cache->entries = NULL;
    cache->sdk = sdk;
    cache->loaded = false;
    if (registered_load(cache)) goto done;
    cache->size = info.size;
    cache->modified = info.modified;
    cache->loaded = true;
  }
  result = 0;
  for (struct registered_entry *entry = cache->entries; entry; entry = entry->next)
    if (!strcmp(entry->value, value)) {
      result = copy_text(component, cap, entry->name) ? -1 : 1;
      break;
    }
done:
  pthread_mutex_unlock(&registered_lock);
  return result;
}

static int env_set(const char *key, const char *value, bool overwrite)
{
  return luna_os_setenv(key, value, overwrite);
}
static int env_default(const char *key, const char *value)
{
  const char *old = getenv(key);
  return old && *old ? 0 : env_set(key, value, true);
}
static const char *env_value(const char *key, const char *fallback)
{
  const char *v = getenv(key);
  return v && *v ? v : fallback;
}
static bool env_true(const char *key)
{
  const char *s = getenv(key);
  return s && *s && strcmp(s, "0");
}
static char *apk_getcwd(char *out, size_t cap)
{
#ifdef _WIN32
  DWORD n = GetCurrentDirectoryW(0, NULL);
  wchar_t *wide = n ? malloc((size_t)n * sizeof *wide) : NULL;
  if (!wide)
    return NULL;
  DWORD got = GetCurrentDirectoryW(n, wide);
  int bytes = got && got < n ? WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, (int)cap, NULL, NULL) : 0;
  free(wide);
  if (!bytes)
    return NULL;
  for (char *p = out; *p; p++)
    if (*p == '\\')
      *p = '/';
  return out;
#else
  return getcwd(out, cap);
#endif
}
static int absolute_path(const char *path, char *out, size_t cap)
{
  if (luna_file_realpath(path, out, cap))
    return 0;
#ifdef _WIN32
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
  wchar_t *input = n ? malloc((size_t)n * sizeof *input) : NULL;
  if (!input)
    return -1;
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, input, n)) {
    free(input);
    return -1;
  }
  DWORD size = GetFullPathNameW(input, 0, NULL, NULL);
  wchar_t *full = size ? malloc((size_t)size * sizeof *full) : NULL;
  DWORD count = full ? GetFullPathNameW(input, size, full, NULL) : 0;
  int bytes = count && count < size ? WideCharToMultiByte(CP_UTF8, 0, full, -1, out, (int)cap, NULL, NULL) : 0;
  free(input);
  free(full);
  if (!bytes)
    return -1;
  for (char *p = out; *p; p++)
    if (*p == '\\')
      *p = '/';
  return 0;
#else
  if (path[0] == '/')
    return copy_text(out, cap, path);
  char cwd[APK_PATH];
  if (!apk_getcwd(cwd, sizeof cwd))
    return -1;
  return path_join(out, cap, cwd, path);
#endif
}
static char *trim(char *s)
{
  while (isspace((unsigned char) * s))
    s++;
  size_t n = strlen(s);
  while (n && isspace((unsigned char)s[n - 1]))
    s[--n] = 0;
  return s;
}
static int config_load(const char *path, const char *package)
{
  FILE *f = open_file(path, "rb");
  if (!f) {
    if (errno == ENOENT)
      return 0;
    return apk_error("cannot read config %s", path);
  }
  char line[APK_META];
  bool match = !package, section = false;
  int result = 0;
  while (fgets(line, sizeof line, f)) {
    if (!strchr(line, '\n') && !feof(f)) {
      result = apk_error("config line too long");
      break;
    }
    char *p = trim(line);
    size_t n = strlen(p);
    if (!*p || *p == '#')
      continue;
    if (*p == '[' && n >= 2 && p[n - 1] == ']') {
      p[n - 1] = 0;
      section = true;
      match = package && !strcmp(trim(p + 1), package);
      continue;
    }
    if (!match || (!package && section))
      continue;
    char *eq = strchr(p, '=');
    if (!eq)
      continue;
    *eq = 0;
    char *key = trim(p), *value = trim(eq + 1);
    if (strncmp(key, "LUNARIA_", 8))
      continue;
    bool valid = true;
    for (const char *k = key; *k; k++)
      if (!(isalnum((unsigned char) * k) || *k == '_'))
        valid = false;
    if (!valid)
      continue;
    n = strlen(value);
    if (n >= 2 && ((value[0] == '"' && value[n - 1] == '"') || (value[0] == '\'' && value[n - 1] == '\''))) {
      value[n - 1] = 0;
      value++;
    }
    if (env_default(key, value)) {
      result = -1;
      break;
    }
  }
  if (ferror(f))
    result = -1;
  fclose(f);
  return result;
}
/* Install selected host faces as Android system resources, preserving a
 * supplied system image. Native Skia/Minikin clients consume fonts.xml. */
static int android_font_write(const char *path,const void *data,size_t size)
{
  FILE *f=fopen(path,"wbx");
  if(!f) return errno==EEXIST ? 0 : -1;
  bool good=fwrite(data,1,size,f)==size;
  if(fclose(f)) good=false;
  if(!good) { remove(path); return -1; }
  return 0;
}
static int android_system_fonts(const char *root)
{
  char path[PATH_MAX];
  if(path_join(path,sizeof path,root,"system/etc/fonts.xml")) return -1;
  luna_file_info info;
  if(!luna_file_infoat(LUNA_AT_FDCWD,path,&info,LUNA_AT_NOFOLLOW)) return 0;
  if(errno!=ENOENT) return -1;
  const char *dirs[]={"system","system/etc","system/fonts"};
  for(unsigned i=0;i<3;++i)
    if(path_join(path,sizeof path,root,dirs[i]) || mkdirs(path)) return -1;
  const char *files[]={"LunariaSans.ttf","LunariaSans-Bold.ttf","LunariaFallback.ttf","LunariaMono.ttf"};
  bool loaded[4]={false};
  for(unsigned i=0;i<4;++i) {
    const void *data;size_t size;
    if(!luna_overlay_system_font(i,&data,&size)) continue;
    char relative[128];snprintf(relative,sizeof relative,"system/fonts/%s",files[i]);
    if(path_join(path,sizeof path,root,relative) || android_font_write(path,data,size)) return -1;
    loaded[i]=true;
  }
  if(!loaded[0]) { errno=ENOENT; return -1; }
  char xml[2048];
  int n=snprintf(xml,sizeof xml,
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<familyset version=\"23\">"
    "<family name=\"sans-serif\"><font weight=\"400\" style=\"normal\">LunariaSans.ttf</font>%s</family>"
    "<alias name=\"serif\" to=\"sans-serif\"/>%s%s</familyset>\n",
    loaded[1]?"<font weight=\"700\" style=\"normal\">LunariaSans-Bold.ttf</font>":"",
    loaded[3]?"<family name=\"monospace\"><font weight=\"400\" style=\"normal\">LunariaMono.ttf</font></family>":"<alias name=\"monospace\" to=\"sans-serif\"/>",
    loaded[2]?"<family><font weight=\"400\" style=\"normal\">LunariaFallback.ttf</font></family>":"");
  if(n<0 || (size_t)n>=sizeof xml || path_join(path,sizeof path,root,"system/etc/fonts.xml")) return -1;
  return android_font_write(path,xml,(size_t)n);
}
/* A device ships its platform libraries as ELF files in /system/lib64, and
 * apps read them (the machine type in libc's header is the usual ABI probe).
 * Alias the real bionic images the runtime loads using the portable .sym.
 * representation, so the file the guest opens is the library it runs. */
/* /system/bin: the zygote's own executables.  A device always has them -- /proc/self/exe
 * names one -- and a process that opens its executable to look at it must find a file, so the
 * image carries app_process64 and app_process32 as well-formed ELF files (an executable
 * with its interpreter, the shape of the real thing) and app_process as the link Android
 * 12 makes to the 64-bit one.  Nothing executes them. */
static int write_elf_stub(const char *path, bool is64, bool library)
{
  unsigned char b[0x4000];
  memset(b, 0, sizeof b);
  const char *interp = is64 ? "/system/bin/linker64" : "/system/bin/linker";
  const size_t interp_len = strlen(interp) + 1;
  if (is64) {
    /* ELF64 header (64 bytes), then PT_PHDR, PT_INTERP, PT_LOAD of 56 bytes each. */
    memcpy(b, "\177ELF\2\1\1", 7);
    b[16] = 3; b[18] = 183;                 /* ET_DYN, EM_AARCH64 */
    b[20] = 1;                              /* EV_CURRENT */
    b[32] = 64;                             /* e_phoff */
    const unsigned nph = library ? 2 : 3;   /* a shared object has no interpreter */
    b[52] = 64; b[54] = 56; b[56] = (unsigned char)nph;  /* e_ehsize, e_phentsize, e_phnum */
    const unsigned off = 64 + nph * 56;
    unsigned char *ph = b + 64;
    ph[0] = 6; ph[4] = 4; ph[8] = 64; ph[16] = 64; ph[32] = nph * 56; ph[40] = nph * 56; ph[48] = 8;
    ph += 56;
    if (!library) {
      ph[0] = 3; ph[4] = 4; ph[8] = off & 0xff; ph[9] = off >> 8; ph[16] = off & 0xff; ph[17] = off >> 8;
      ph[32] = interp_len; ph[40] = interp_len; ph[48] = 1;
      ph += 56;
    }
    ph[0] = 1; ph[4] = 5; ph[32] = 0; ph[33] = 0x40; ph[40] = 0; ph[41] = 0x40; ph[49] = 0x40;  /* R+X, 0x4000 */
    if (!library) memcpy(b + off, interp, interp_len);
  } else {
    /* ELF32 header (52 bytes), then three 32-byte program headers. */
    memcpy(b, "\177ELF\1\1\1", 7);
    b[16] = 3; b[18] = 40;                  /* ET_DYN, EM_ARM */
    b[20] = 1;
    b[28] = 52;                             /* e_phoff */
    b[36] = 0; b[37] = 0; b[38] = 0; b[39] = 5;   /* EF_ARM_EABI_VER5 */
    const unsigned nph = library ? 2 : 3;
    b[40] = 52; b[42] = 32; b[44] = (unsigned char)nph;  /* e_ehsize, e_phentsize, e_phnum */
    const unsigned off = 52 + nph * 32;
    unsigned char *ph = b + 52;
    ph[0] = 6; ph[4] = 52; ph[8] = 52; ph[16] = nph * 32; ph[20] = nph * 32; ph[24] = 4; ph[28] = 4;
    ph += 32;
    if (!library) {
      ph[0] = 3; ph[4] = off & 0xff; ph[5] = off >> 8; ph[8] = off & 0xff; ph[9] = off >> 8;
      ph[16] = interp_len; ph[20] = interp_len; ph[24] = 4; ph[28] = 1;
      ph += 32;
    }
    ph[0] = 1; ph[16] = 0; ph[17] = 0x40; ph[20] = 0; ph[21] = 0x40; ph[24] = 5; ph[29] = 0x10;
    if (!library) memcpy(b + off, interp, interp_len);
  }
  /* An existing file stays: it may be a newer image, and the guest never writes /system. */
  luna_file_info info;
  if (!luna_file_infoat(LUNA_AT_FDCWD, path, &info, LUNA_AT_NOFOLLOW)) return 0;
  FILE *f = luna_file_fopen(path, "wb");
  if (!f) return apk_error("cannot create %s: %s", path, strerror(errno));
  const bool ok = fwrite(b, 1, sizeof b, f) == sizeof b;
  if (fclose(f) || !ok) return apk_error("cannot write %s: %s", path, strerror(errno));
  return 0;
}
static int android_system_bin(const char *root)
{
  char dir[PATH_MAX], file[PATH_MAX], usr[PATH_MAX];
  if (path_join(dir, sizeof dir, root, "system/bin") || mkdirs(dir) ||
      path_join(usr, sizeof usr, root, "system/usr/share") || mkdirs(usr))
    return -1;
  if (path_join(file, sizeof file, dir, "app_process64")) return -1;
  const char *sys = getenv("LUNARIA_SYSLIB_DIR");
  char image[PATH_MAX];
  luna_file_info info;
  if (sys && *sys && path_join(image, sizeof image, sys, "android/system/bin/app_process64"))
    return -1;
  if (sys && *sys && !luna_file_infoat(LUNA_AT_FDCWD, image, &info, 0)) {
    if (copy_system_image(image, file))
      return apk_error("cannot install %s: %s", file, strerror(errno));
  } else if (write_elf_stub(file, true, false)) {
    return -1;
  }
  if (path_join(file, sizeof file, dir, "app_process32") || write_elf_stub(file, false, false)) return -1;
  /* /system/bin/app_process is the link to the 64-bit zygote binary on a 64-bit device. */
  if (path_join(file, sizeof file, dir, "app_process")) return -1;
  if (luna_file_infoat(LUNA_AT_FDCWD, file, &info, LUNA_AT_NOFOLLOW) &&
      luna_symlink_create("app_process64", file))
    return apk_error("cannot link %s: %s", file, strerror(errno));
  return 0;
}
/* Copy <sys>/android/apex/<module>/<subdir>/ recursively into the device's
 * /apex/<module>/<subdir>/.  Returns 0 when copied, 1 when there is no such image, -1 on error. */
static int install_android_apex_dir(const char *from, const char *to)
{
  luna_directory *dir = luna_directory_open(from);
  if (!dir) return 1;
  int result = 0;
  if (mkdirs(to)) result = -1;
  for (luna_directory_entry *e; result == 0 && (e = luna_directory_read(dir));) {
    char src[PATH_MAX], dst[PATH_MAX];
    luna_file_info info;
    if (e->d_name[0] == '.' || path_join(src, sizeof src, from, e->d_name) ||
        path_join(dst, sizeof dst, to, e->d_name)) continue;
    if (luna_file_infoat(LUNA_AT_FDCWD, src, &info, 0)) continue;
    if ((info.mode & 0170000) == 0040000) {
      if (install_android_apex_dir(src, dst) == -1) result = -1;
    } else if ((info.mode & 0170000) == 0100000 && copy_system_image(src, dst)) {
      result = apk_error("cannot install %s: %s", dst, strerror(errno));
    }
  }
  luna_directory_close(dir);
  return result;
}
static int install_android_apex(const char *root, const char *sys, const char *module, const char *subdir)
{
  char from[PATH_MAX], to[PATH_MAX], rel[PATH_MAX];
  if (snprintf(rel, sizeof rel, "android/apex/%s/%s", module, subdir) >= (int)sizeof rel ||
      path_join(from, sizeof from, sys, rel)) return -1;
  if (snprintf(rel, sizeof rel, "apex/%s/%s", module, subdir) >= (int)sizeof rel ||
      path_join(to, sizeof to, root, rel)) return -1;
  return install_android_apex_dir(from, to) == -1 ? -1 : 0;
}
static bool have_android_apex(const char *sys, const char *module)
{
  char probe[PATH_MAX], rel[PATH_MAX];
  luna_file_info info;
  if (!sys || !*sys || snprintf(rel, sizeof rel, "android/apex/%s/lib64", module) >= (int)sizeof rel ||
      path_join(probe, sizeof probe, sys, rel)) return false;
  return !luna_file_infoat(LUNA_AT_FDCWD, probe, &info, 0);
}

static int android_system_library_alias(const char *path, const char *target)
{
  char existing[128];
  const size_t length = strlen(target);
  ptrdiff_t n = luna_symlink_readlink(path, existing, sizeof existing);
  luna_file_info info;
  if (n < 0 && !luna_file_infoat(LUNA_AT_FDCWD, path, &info, LUNA_AT_NOFOLLOW)) {
    /* A regular file left by an older image can mask the guest link. */
    if (luna_symlink_unlink(path)) return -1;
    n = luna_symlink_readlink(path, existing, sizeof existing);
  }
  if (n == (ptrdiff_t)length && !memcmp(target, existing, length)) return 0;
  if (n >= 0 && luna_symlink_unlink(path)) return -1;
  return luna_symlink_create(target, path);
}

static int android_system_libs(const char *root)
{
  static const struct { const char *name, *backing; bool bionic; } libs[] = {
    {"libc.so", "libc-pure.so", true}, {"libm.so", "libm.so", true},
    {"libdl.so", "libdl.so", true}, {"liblog.so", "liblog.so", false},
    {"libz.so", "libz.so", false}, {"libstdc++.so", "libstdc++.so", false},
    {"libc++.so", "libc++.so", false},
  };
  const char *sys = getenv("LUNARIA_SYSLIB_DIR");
  const bool runtime_apex = lunaria_sdk_int() >= 29;
  static const char *const dirs[] = {"lib64", "lib"};
  for (unsigned d = 0; d < 2; ++d) {
    char dir[PATH_MAX], apex[PATH_MAX], src[PATH_MAX], dst[PATH_MAX];
    if (snprintf(dir, sizeof dir, "%s/system/%s", root, dirs[d]) >= (int)sizeof dir ||
        mkdirs(dir)) return -1;
    if (runtime_apex &&
        (snprintf(apex, sizeof apex, "%s/apex/com.android.runtime/%s/bionic", root, dirs[d])
           >= (int)sizeof apex || mkdirs(apex))) return -1;
    for (unsigned i = 0; i < sizeof libs / sizeof libs[0]; ++i) {
      luna_file_info info;
      const bool in_apex = runtime_apex && libs[i].bionic;
      if (path_join(dst, sizeof dst, in_apex ? apex : dir, libs[i].name)) return -1;
      bool have_image = false;
      if (d == 0 && sys && *sys) {
        int n = snprintf(src, sizeof src, "%s/android/system/lib64/%s", sys, libs[i].name);
        have_image = !libs[i].bionic && n >= 0 && (size_t)n < sizeof src &&
          !luna_file_infoat(LUNA_AT_FDCWD, src, &info, 0);
        if (!have_image)
          have_image = !path_join(src, sizeof src, sys, libs[i].backing) &&
            !luna_file_infoat(LUNA_AT_FDCWD, src, &info, 0);
      }
      /* The platform's own libc/libm/libdl are installed below from the real image. */
      if (in_apex && d == 0 && have_android_apex(sys, "com.android.runtime")) {
        /* fall through to the /system link only */
      } else
      /* The 64-bit images are the ones the runtime has. */
      if (have_image) {
        if (copy_system_image(src, dst))
          return apk_error("cannot install system library %s: %s", dst, strerror(errno));
      } else if (write_elf_stub(dst, d == 0, true)) {
        return -1;
      }
      if (in_apex) {
        char link[PATH_MAX], target[128];
        if (path_join(link, sizeof link, dir, libs[i].name)) return -1;
        snprintf(target, sizeof target, "/apex/com.android.runtime/%s/bionic/%s",
                 dirs[d], libs[i].name);
        if (android_system_library_alias(link, target))
          return apk_error("cannot link %s: %s", link, strerror(errno));
      }
    }
  }
  /* A real platform image, when one was extracted beside the runtime
 * (scripts/extract-android-apex.sh): every APEX library a device has is installed as it
 * shipped, so a process that reads /apex/<module>/lib64 sees the files of the platform it is told
 * it runs on, not placeholders. */
  if (sys && *sys && install_android_apex(root, sys, "com.android.runtime", "lib64") == -1) return -1;
  if (runtime_apex && sys && *sys &&
      install_android_apex(root, sys, "com.android.runtime", "bin") == -1) return -1;
  if (runtime_apex) {
    static const char target[] = "/apex/com.android.runtime/bin/linker64";
    char image[PATH_MAX], link[PATH_MAX];
    luna_file_info info;
    if (path_join(image, sizeof image, root, target + 1) ||
        path_join(link, sizeof link, root, "system/bin/linker64")) return -1;
    if (!luna_file_infoat(LUNA_AT_FDCWD, image, &info, 0)) {
      if (luna_symlink_create(target, link) && errno != EEXIST)
        return apk_error("cannot link %s: %s", link, strerror(errno));
    } else if (errno != ENOENT) {
      return apk_error("cannot inspect %s: %s", image, strerror(errno));
    }
  }
  if (sys && *sys && install_android_apex(root, sys, "com.android.art", "lib64") == -1) return -1;
  if (sys && *sys && lunaria_sdk_int() >= 31 && !have_android_apex(sys, "com.android.art")) {
    static const char *const art[] = {
      "libart.so", "libartbase.so", "libdexfile.so", "libnativeloader.so",
    };
    char dir[PATH_MAX];
    if (path_join(dir, sizeof dir, root, "apex/com.android.art/lib64") ||
        mkdirs(dir)) return -1;
    for (size_t i = 0; i < sizeof art / sizeof art[0]; ++i) {
      char src[PATH_MAX], dst[PATH_MAX];
      luna_file_info info;
      if (path_join(src, sizeof src, sys, art[i]) ||
          path_join(dst, sizeof dst, dir, art[i])) return -1;
      if (luna_file_infoat(LUNA_AT_FDCWD, src, &info, 0)) {
        if (errno == ENOENT) continue;
        return -1;
      }
      if (copy_system_image(src, dst))
        return apk_error("cannot install ART library %s: %s", dst, strerror(errno));
    }
  }
  return 0;
}
static bool suffix(const char *s, const char *ext);

/* Read the launcher's display inputs before creating its first window.
 * Stored nested APKs need only central-directory and Manifest reads; a
 * deflated nested APK requires a temporary seekable stream. */
static int launcher_display_metadata(struct zip *outer, const char *path, bool container,
                                     struct manifest *m, const char *conf)
{
  struct zip candidate = {0};
  int result = -1;
  if (container) {
    bool found = false;
    for (size_t i = 0; i < outer->count; ++i) {
      const struct zip_entry *e = outer->entries + i;
      if (!suffix(e->name, ".apk")) continue;
      if (e->encrypted) goto done;
      if (e->method == 0) {
        uint64_t at;
        if (!zip_data_offset(outer, e, &at) ||
            zip_open_range(&candidate, path, at, e->size, NULL)) goto done;
      } else {
        candidate.f = tmpfile();
        if (!candidate.f || zip_to_file(outer, e, candidate.f, NULL, NULL) ||
            fflush(candidate.f)) goto done;
        candidate.size = e->size;
        if (zip_index(&candidate, e->name, NULL)) goto done;
      }
      int parsed = manifest_zip(&candidate, m);
      zip_close(&candidate);
      if (parsed) goto done;
      if (!*m->split) {
        found = true;
        break;
      }
    }
    if (!found) {
      apk_error("container has no base APK");
      goto done;
    }
  }
  if (config_load(conf, m->package)) goto done;
  if (*m->orientation) result = env_set("ANDROID_SCREEN_ORIENTATION", m->orientation, true);
  else {
    luna_os_unsetenv("ANDROID_SCREEN_ORIENTATION");
    result = 0;
  }
done:
  zip_close(&candidate);
  return result;
}

static int copy_file(const char *source, const char *target)
{
  if (!strcmp(source, target))
    return 0;
  FILE *in = open_file(source, "rb");
  if (!in)
    return -1;
  FILE *out = open_file(target, "wb");
  if (!out) {
    fclose(in);
    return -1;
  }
  char buf[65536];
  size_t n;
  int r = 0;
  luna_file_info info;
  struct extraction_progress progress = {.count = 1, .name = target};
  bool have_info = !luna_file_infoat(LUNA_AT_FDCWD, source, &info, 0);
  bool report = have_info && info.size >= 32 * 1048576;
  if (report) {
    progress.total = info.size;
    fprintf(stderr, "[apk] Copying: %s -> %s\n", source, target);
    extraction_report(&progress, true);
  }
  while ((n = fread(buf, 1, sizeof buf, in))) {
    if (luna_launcher_cancelled()) {
      r = -1;
      break;
    }
    if (fwrite(buf, 1, n, out) != n) {
      r = -1;
      break;
    }
    if (report) {
      progress.bytes += n;
      extraction_report(&progress, false);
    }
  }
  if (ferror(in))
    r = -1;
  fclose(in);
  if (fclose(out))
    r = -1;
  /* A package cache is another view of the installed archive. Recreating it
   * must not turn an unchanged APK into an apparent package update. */
  if (!r && have_info) {
    const luna_file_time times[2] = {info.accessed, info.modified};
    if (luna_file_timesat(LUNA_AT_FDCWD, target, times, 0)) r = -1;
  }
  if (r)
    luna_file_unlinkat(LUNA_AT_FDCWD, target, 0);
  else if (report) {
    progress.files = 1;
    extraction_report(&progress, true);
  }
  return r;
}
/* System images are regular files. A symlink to the host image would expose
 * the host namespace through lstat/readlink and break guest path resolution. */
static int copy_system_image(const char *src, const char *dst)
{
  luna_file_info a, b;
  if (luna_file_infoat(LUNA_AT_FDCWD, src, &a, 0)) return -1;
  if (!luna_file_infoat(LUNA_AT_FDCWD, dst, &b, LUNA_AT_NOFOLLOW)) {
    if ((b.mode & 0170000) == 0100000 && b.size == a.size &&
        b.modified.seconds == a.modified.seconds &&
        b.modified.nanoseconds == a.modified.nanoseconds) return 0;
    if (luna_file_unlinkat(LUNA_AT_FDCWD, dst, 0)) return -1;
  } else if (errno != ENOENT) return -1;
  if (!luna_file_link(src, dst)) return 0;
  return copy_file(src, dst);
}
static int materialize(const char *source, const char *target)
{
  if (exists(target)) {
    luna_file_info original, cached;
    if (luna_file_infoat(LUNA_AT_FDCWD, source, &original, 0) ||
        luna_file_infoat(LUNA_AT_FDCWD, target, &cached, 0)) return -1;
    if (original.size != cached.size) return apk_error("cached file size differs from source: %s", target);
    if (original.modified.seconds != cached.modified.seconds ||
        original.modified.nanoseconds != cached.modified.nanoseconds) {
      const luna_file_time times[2] = {original.accessed, original.modified};
      return luna_file_timesat(LUNA_AT_FDCWD, target, times, 0);
    }
    return 0;
  }
  if (!luna_file_link(source, target))
    return 0;
  return copy_file(source, target);
}
/* The optional Google system packages use Android's ordinary source paths.
 * Keep the original archive too: a component host needs all of its splits. */
static const struct {
  const char *package, *path;
} google_packages[] = {
  {"com.google.android.gms", "system/product/priv-app/PrebuiltGmsCore/PrebuiltGmsCore.apk"},
  {"com.android.vending", "system/product/priv-app/Phonesky/Phonesky.apk"},
  {"com.google.android.gsf", "system/product/priv-app/GoogleServicesFramework/GoogleServicesFramework.apk"},
};
static const char *google_package_path(const char *package)
{
  for (size_t i = 0; i < sizeof google_packages / sizeof google_packages[0]; ++i)
    if (!strcmp(package, google_packages[i].package)) return google_packages[i].path;
  return NULL;
}
static int system_archive_path(const char *root, const char *package, char *out, size_t cap)
{
  char rel[512];
  if (!root || !*root || !package || !package_valid(package)) return -1;
  if (snprintf(rel, sizeof rel, "system/packages/%s.apk", package) >= (int)sizeof rel) return -1;
  return path_join(out, cap, root, rel);
}
int luna_apk_system_archive(const char *package, char *out, size_t cap)
{
  const char *root = getenv("LUNARIA_DATA_ROOT");
  if (!system_archive_path(root, package, out, cap) && exists(out)) return 0;
  const char *rel = package ? google_package_path(package) : NULL;
  return rel && root && !path_join(out, cap, root, rel) && exists(out) ? 0 : -1;
}
static bool google_package_installed_input(const char *root, const char *system_path,
                                           const char *package, const char *input)
{
  char installed[APK_PATH], canonical[APK_PATH];
  if (!luna_apk_system_archive(package, installed, sizeof installed) &&
      luna_file_realpath(installed, canonical, sizeof canonical) && !strcmp(input, canonical))
    return true;
  return !path_join(installed, sizeof installed, root, system_path) &&
         luna_file_realpath(installed, canonical, sizeof canonical) && !strcmp(input, canonical);
}
static int system_publish_file(const char *source, const char *target, bool link)
{
  char dir[APK_PATH], temp[APK_PATH], actual[APK_PATH];
  if (luna_file_realpath(target, actual, sizeof actual) && !strcmp(source, actual)) return 0;
  if (copy_text(dir, sizeof dir, target)) return -1;
  char *slash = strrchr(dir, '/');
  if (!slash) return -1;
  *slash = 0;
  if (mkdirs(dir) || snprintf(temp, sizeof temp, "%s/.install-XXXXXX", dir) >= (int)sizeof temp) return -1;
  int fd = luna_file_mkstemp(temp);
  if (fd < 0) return -1;
  luna_fd_close(fd);
  int result;
  /* A hard link where the volume has them, else the layer's own symlink (exFAT, FAT): either way the
   * installed bytes exist once instead of once per guest process. */
  if (link && !luna_file_unlink(temp) && (!luna_file_link(source, temp) || !luna_symlink_create(source, temp))) result = 0;
  else result = copy_file(source, temp);
  if (!result) result = luna_file_rename(temp, target);
  if (result) luna_file_unlink(temp);
  return result;
}
static int google_package_install(const char *root, const char *package,
                                  const char *archive, const char *base, bool container)
{
  const char *rel = google_package_path(package);
  char original[APK_PATH], installed[APK_PATH];
  if (!rel) return apk_error("select a Google Play services, Play Store, or Google Services Framework APK/XAPK");
  if (system_archive_path(root, package, original, sizeof original) ||
      path_join(installed, sizeof installed, root, rel) ||
      system_publish_file(archive, original, false) ||
      system_publish_file(container ? base : original, installed, !container))
    return apk_error("cannot install system package %s: %s", package, strerror(errno));
  fprintf(stderr, "[apk] system package installed: %s in %s\n", package, root);
  printf("system_package=%s\nsystem_archive=%s\n", package, original);
  return 0;
}

/* Publish installed system APKs in each process's Android filesystem view.
 * PackageManager and native open() then observe the same installed bytes. */
static int android_system_packages(const char *root, const char *device_root)
{
  const bool enabled = luna_google_services_enabled();
  for (size_t i = 0; i < sizeof google_packages / sizeof google_packages[0]; ++i) {
    const char *relative = google_packages[i].path;
    char source[APK_PATH], target[APK_PATH];
    luna_file_info original, installed;
    if (path_join(source, sizeof source, root, relative) ||
        path_join(target, sizeof target, device_root, strchr(relative, '/') + 1))
      return -1;
    if (!enabled) {   /* a device without GMS: take back what an earlier run published */
      (void)luna_file_unlink(target);
      continue;
    }
    if (luna_file_infoat(LUNA_AT_FDCWD, source, &original, 0)) {
      if (errno == ENOENT) continue;
      return -1;
    }
    /* Already the same file (hard link or symlink to the installed archive): nothing to publish.  An
     * older private copy has its own inode and is replaced by a link. */
    if (!luna_file_infoat(LUNA_AT_FDCWD, target, &installed, 0) &&
        installed.inode == original.inode && installed.device == original.device)
      continue;
    if (system_publish_file(source, target, true))
      return apk_error("cannot publish system APK %s: %s", target, strerror(errno));
  }
  return 0;
}

int luna_apk_google_profile_list(char (*names)[65], int max)
{
  if (max < 1) return 0;
  snprintf(names[0], 65, "default");
  int n = 1;
  const char *root = getenv("LUNARIA_DATA_ROOT");
  char dir[APK_PATH], path[APK_PATH];
  if (!root || path_join(dir, sizeof dir, root, "system/gms")) return n;
  luna_directory *d = luna_directory_open(dir);
  if (!d) return n;
  luna_directory_entry *entry;
  while (n < max && (entry = luna_directory_read(d))) {
    if (!luna_google_profile_valid(entry->d_name) || luna_streq(entry->d_name, "default")) continue;
    if (!path_join(path, sizeof path, dir, entry->d_name) && directory(path))
      copy_text(names[n++], 65, entry->d_name);
  }
  luna_directory_close(d);
  return n;
}
int luna_apk_google_profile_accounts(const char *profile)
{
  char dir[APK_PATH], path[APK_PATH], line[8192];
  if (luna_google_accounts_directory(getenv("LUNARIA_DATA_ROOT"), profile, dir, sizeof dir) ||
      path_join(path, sizeof path, dir, "accounts.tsv")) return 0;
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  int n = 0;
  while (fgets(line, sizeof line, f)) {
    if (strncmp(line, "A\t", 2)) continue;
    const char *type = strchr(line + 2, '\t');
    if (type && !strncmp(type + 1, "com.google\t", 11)) ++n;
  }
  fclose(f);
  return n;
}
int luna_apk_google_profile_create(char *out, size_t cap)
{
  const char *root = getenv("LUNARIA_DATA_ROOT");
  char parent[APK_PATH], dir[APK_PATH], id[65];
  if (!root || cap < 6 || path_join(parent, sizeof parent, root, "system/gms") || mkdirs(parent)) return -1;
  for (int k = 2; k < 10000; ++k) {
    snprintf(id, sizeof id, "gms-%d", k);
    if (strlen(id) >= cap) return -1;
    bool occupied = false;
    for (size_t i = 0; i < sizeof google_packages / sizeof google_packages[0]; ++i) {
      char rel[512];
      snprintf(rel, sizeof rel, "profiles/%s/%s", google_packages[i].package, id);
      if (path_join(dir, sizeof dir, root, rel)) return -1;
      if (exists(dir)) occupied = true;
    }
    if (occupied) continue;
    if (path_join(dir, sizeof dir, parent, id)) return -1;
    if (!luna_file_mkdir(dir, 0700)) return copy_text(out, cap, id);
    if (errno != EEXIST) return -1;
  }
  return -1;
}
/* Separate processes must not open the same environment's sign-in flow twice.
 * Component hosts keep running normally: only the explicit account UI locks. */
static int google_sign_in_enter(const char *root, const char *profile)
{
  char dir[APK_PATH], path[APK_PATH];
  if (google_sign_in_lock >= 0) return 0;
  if (luna_google_accounts_directory(root, profile, dir, sizeof dir) || mkdirs(dir) ||
      path_join(path, sizeof path, dir, "signin.lock")) return -1;
  int fd = luna_file_open(path, O_RDWR | O_CREAT | LUNA_FILE_CLOEXEC, 0600);
  if (fd < 0) return -1;
  if (luna_file_lock(fd, 0, 1, 0, 1, 0)) {
    luna_fd_close(fd);
    return apk_error("Google sign-in is already open for environment %s", profile);
  }
  google_sign_in_lock = fd;
  return 0;
}

/* A device has one Play services; each launcher here runs its own, and the stores it opens
 * (LevelDB's LOCK, SQLite, DataStore) admit a single opener, so two apps sharing a Google
 * environment collided ("lock .../app_hk_db/LOCK: already held").  A launcher therefore claims
 * a Google environment for as long as it or any process it spawned lives: the claim is an open
 * file lock that survives exec and is inherited by the component hosts.  The configured
 * environment is taken when free; otherwise the first idle one, otherwise a new one. */
static int google_claim_try(const char *dir, const char *name)
{
  char path[APK_PATH], file[96];
  snprintf(file, sizeof file, "%s.lock", name);
  if (path_join(path, sizeof path, dir, file)) return -1;
  int fd = luna_file_open(path, O_RDWR | O_CREAT, 0600);   /* no CLOEXEC: the claim outlives exec */
  if (fd < 0) return -1;
  if (luna_file_lock(fd, 0, 1, 0, 1, 0)) {
    luna_fd_close(fd);
    return -1;
  }
  return fd;
}
static int google_environment_claim(const char *root)
{
  if (getenv("LUNARIA_GMS_CLAIM")) return 0;   /* re-entered after exec: still held */
  char dir[APK_PATH], names[64][65], chosen[65];
  const char *want = luna_google_profile_current();
  if (path_join(dir, sizeof dir, root, "system/gms-claims") || mkdirs(dir)) return -1;
  int fd = google_claim_try(dir, want);
  if (fd >= 0) return copy_text(chosen, sizeof chosen, want) ? -1 : env_set("LUNARIA_GMS_CLAIM", chosen, true);
  int count = luna_apk_google_profile_list(names, 64);
  for (int i = 0; i < count && fd < 0; ++i)
    if (strcmp(names[i], want) && (fd = google_claim_try(dir, names[i])) >= 0)
      copy_text(chosen, sizeof chosen, names[i]);
  if (fd < 0) {
    if (luna_apk_google_profile_create(chosen, sizeof chosen) || (fd = google_claim_try(dir, chosen)) < 0)
      return apk_error("cannot claim a Google services environment");
  }
  fprintf(stderr, "[gms] environment %s is in use by another launcher; using %s\n", want, chosen);
  return env_set("LUNARIA_GMS_PROFILE", chosen, true) || env_set("LUNARIA_GMS_CLAIM", chosen, true);
}

static bool profile_valid(const char *s)
{
  size_t n = strlen(s);
  if (!n || n > 64 || !(isalnum((unsigned char)s[0]) || s[0] == '_'))
    return false;
  for (size_t i = 0; i < n; i++)
    if (!(isalnum((unsigned char)s[i]) || s[i] == '_' || s[i] == '.' || s[i] == '-'))
      return false;
  return true;
}
static int profiles_list(const char *root, const char *package)
{
  puts("default");
  char dir[APK_PATH], relative[512];
  snprintf(relative, sizeof relative, "profiles/%s", package);
  if (path_join(dir, sizeof dir, root, relative))
    return -1;
  luna_directory *d = luna_directory_open(dir);
  if (!d)
    return errno == ENOENT ? 0 : -1;
  luna_directory_entry *e;
  while ((e = luna_directory_read(d))) {
    char path[APK_PATH];
    if (profile_valid(e->d_name) && !path_join(path, sizeof path, dir, e->d_name) && directory(path))
      puts(e->d_name);
  }
  return luna_directory_close(d);
}
static int append_name(char ***names, size_t *count, size_t *capacity, const char *name)
{
  if (*count >= *capacity) {
    if (*capacity > SIZE_MAX / 2 / sizeof **names) return -1;
    size_t next = *capacity ? *capacity * 2 : 8;
    char **grown = realloc(*names, next * sizeof *grown);
    if (!grown) return -1;
    *names = grown;
    *capacity = next;
  }
  char *copy = strdup(name);
  if (!copy) return -1;
  (*names)[(*count)++] = copy;
  return 0;
}
static int profiles_choose(const char *root, const char *package, char *choice, size_t capacity)
{
  char dir[APK_PATH], relative[512];
  snprintf(relative, sizeof relative, "profiles/%s", package);
  if (path_join(dir, sizeof dir, root, relative)) return -1;
  luna_directory *d = luna_directory_open(dir);
  if (!d) return errno == ENOENT ? copy_text(choice, capacity, "default") : -1;

  char **names = NULL;
  size_t count = 1, allocated = 0;
  int result = -1;
  luna_directory_entry *entry;
  while ((entry = luna_directory_read(d))) {
    char path[APK_PATH];
    if (!profile_valid(entry->d_name) || luna_streq(entry->d_name, "default")) continue;
    if (path_join(path, sizeof path, dir, entry->d_name)) goto done;
    if (!directory(path)) continue;
    if (append_name(&names, &count, &allocated, entry->d_name)) goto done;
  }
  int failed = luna_directory_close(d);
  d = NULL;
  if (failed) goto done;
  if (count == 1) return copy_text(choice, capacity, "default");

  names[0] = "default";
  result = luna_launcher_choose(package, (const char *const *)names,
                                (const char *const *)names, count, choice, capacity);
  if (result) apk_error("profile selection requires the launch window; use --profile NAME for a headless run");
done:
  if (d) luna_directory_close(d);
  for (size_t i = 1; i < count; ++i) free(names[i]);
  free(names);
  return result;
}
/* AOSP system/timezone output_data/iana/tzdata, IANA 2025a.
 * Native runtimes read the packed TZif index directly from the system image. */
static int android_tzdata(const char *exedir, const char *device_root)
{
  char src[APK_PATH], dir[APK_PATH], dst[APK_PATH];
  const int sdk = lunaria_sdk_int();
  const char *relative = sdk >= 30 ? "apex/com.android.tzdata/etc/tz" :
                         sdk == 29 ? "apex/com.android.runtime/etc/tz" :
                                     "system/usr/share/zoneinfo";
  if (path_join(src, sizeof src, exedir, "system/tzdata")) return -1;
  if (!exists(src)) return 0;
  if (path_join(dir, sizeof dir, device_root, relative) || mkdirs(dir) ||
      path_join(dst, sizeof dst, dir, "tzdata")) return -1;
  return copy_system_image(src, dst);
}

static int profile_storage(const char *exedir, const char *root, const char *package, const char *profile)
{
  if (!profile_valid(profile) || !package_valid(package))
    return apk_error("invalid profile or package name");
  char relative[512], common[APK_PATH], private_dir[APK_PATH], path[APK_PATH];
  char google_root[APK_PATH];
  const char *storage_root = root, *storage_profile = profile;
  if (google_package_path(package) && strcmp(profile, "default")) {
    if (luna_google_environment_root(root, profile, google_root, sizeof google_root)) return -1;
    storage_root = google_root;
    storage_profile = "default";
  }
  snprintf(relative, sizeof relative, "data/%s", package);
  if (path_join(common, sizeof common, storage_root, relative))
    return -1;
  if (luna_streq(storage_profile, "default")) {
    if (copy_text(private_dir, sizeof private_dir, common))
      return -1;
  } else {
    snprintf(relative, sizeof relative, "profiles/%s/%s", package, profile);
    if (path_join(private_dir, sizeof private_dir, root, relative))
      return -1;
  }
  static const struct {
    const char *key, *subdir;
  } dirs[] = {
    {"ANDROID_EXTERNAL_FILES_DIR", "external/files"}, {"ANDROID_EXTERNAL_CACHE_DIR", "external/cache"},
    {"ANDROID_EXTERNAL_STORAGE_DIR", "external/storage"}, {"ANDROID_FILES_DIR", "files"},
    {"ANDROID_CACHE_DIR", "cache"}, {"ANDROID_CODE_CACHE_DIR", "code_cache"},
    {"ANDROID_DATABASES_DIR", "databases"}, {"ANDROID_NO_BACKUP_DIR", "no_backup"},
    {"ANDROID_PREFS_DIR", "shared_prefs"},
  };
  /* ContextImpl creates private data leaves with 0771, and cache leaves
   * with the setgid bit. Preserve permissions on existing directories. */
  for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; ++i) {
    const char *subdir = dirs[i].subdir;
    const bool external = !strncmp(subdir, "external/", 9);
    if (path_join(path, sizeof path, external ? common : private_dir, subdir))
      return -1;
    const bool existed = directory(path);
    if (mkdirs(path)) return -1;
#ifndef _WIN32
    if (!external && !existed) {
      const unsigned mode = luna_streq(subdir, "cache") || luna_streq(subdir, "code_cache") ? 02771 : 0771;
      if (luna_file_chmodat(LUNA_AT_FDCWD, path, mode, 0)) return -1;
    }
#endif
    if (env_set(dirs[i].key, path, true)) return -1;
  }
  if (path_join(path, sizeof path, common, "obb") || mkdirs(path) || env_set("ANDROID_EXTERNAL_OBB_DIR", path, true))
    return -1;
  /* vold creates the app's directories on shared storage when the package is installed:
   * Android/data/<pkg> (holding files and cache), Android/obb and Android/media.  Those two
   * subdirectories resolve to external/files and external/cache; these entries make the
   * package directory itself, and the Android/ tree around it, exist and list as on a device. */
  static const char *const shared[] = {"Android/data/%s/files", "Android/data/%s/cache",
                                       "Android/obb", "Android/media"};
  for (size_t i = 0; i < sizeof shared / sizeof shared[0]; ++i) {
    char sub[PATH_MAX], tail[PATH_MAX];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
    snprintf(tail, sizeof tail, shared[i], package);
#pragma GCC diagnostic pop
    if (path_join(sub, sizeof sub, common, "external/storage") || path_join(path, sizeof path, sub, tail) || mkdirs(path))
      return -1;
  }
  /* Like the app directories above, the device filesystem belongs to the
   * selected profile. exec retains the previous launch's environment. */
  if (path_join(path, sizeof path, private_dir, "device-root") || env_set("LUNARIA_GUEST_ROOT", path, true) || mkdirs(path) || luna_android_fs_prepare(path) || android_system_bin(path) || android_system_fonts(path) || android_system_libs(path) || android_tzdata(exedir, path) || android_system_packages(root, path))
    return -1;
  return env_set("LUNARIA_PROFILE", profile, true);
}
static bool suffix(const char *s, const char *ext)
{
  size_t n = strlen(s), k = strlen(ext);
  return n >= k && !strcasecmp(s + n - k, ext);
}
/* APKMirror's older .apkm files are not ZIPs: a 66-byte header names an
 * Argon2 password hash and an XChaCha20-Poly1305 secretstream.  UnApkm
 * (souramoo, 2020) documents the layout; the chunks decrypt to the ordinary
 * ZIP that current .apkm files already are.  libsodium is optional: load it
 * only for this format so plain packages keep the usual dependencies. */
#define APKM_HEADER_SIZE 66
#define APKM_MAX_CHUNK   (64u * 1024u * 1024u)
#define APKM_MAX_MEMORY  (512u * 1024u * 1024u)
static const char apkm_password[] = "#$%@#dfas4d00fFSDF9GSD56$^53$%7WRGF3dzzqasD!@";
typedef int (*apkm_pwhash_fn)(unsigned char *, unsigned long long, const char *,
                              unsigned long long, const unsigned char *,
                              unsigned long long, size_t, int);
typedef int (*apkm_stream_init_fn)(unsigned char *, const unsigned char *,
                                   const unsigned char *);
typedef int (*apkm_stream_pull_fn)(unsigned char *, unsigned char *,
                                   unsigned long long *, unsigned char *,
                                   const unsigned char *, unsigned long long,
                                   const unsigned char *, unsigned long long);
struct apkm_crypto {
  void *library;
  apkm_pwhash_fn pwhash;
  apkm_stream_init_fn init;
  apkm_stream_pull_fn pull;
};
static bool zip_signature(const char *path)
{
  unsigned char sig[4];
  FILE *f = open_file(path, "rb");
  if (!f)
    return false;
  bool zip = fread(sig, 1, sizeof sig, f) == sizeof sig &&
             (!memcmp(sig, "PK\003\004", 4) || !memcmp(sig, "PK\005\006", 4) ||
              !memcmp(sig, "PK\007\010", 4));
  fclose(f);
  return zip;
}
static int apkm_crypto_load(struct apkm_crypto *crypto)
{
  static const char *const names[] = {
#ifdef _WIN32
    "libsodium.dll", "sodium.dll",
#elif defined(__APPLE__)
    "libsodium.23.dylib", "libsodium.dylib",
#else
    "libsodium.so.23", "libsodium.so.26", "libsodium.so",
#endif
  };
  for (size_t i = 0; i < sizeof names / sizeof names[0] && !crypto->library; ++i)
    crypto->library = luna_os_library_open_local(names[i]);
  if (!crypto->library)
    return apk_error("encrypted APKM needs libsodium");
  void *symbol;
#define APKM_BIND(field, name) \
  do { \
    symbol = luna_os_library_symbol(crypto->library, name); \
    if (!symbol) { \
      luna_os_library_close(crypto->library); \
      crypto->library = NULL; \
      return apk_error("libsodium is missing %s", name); \
    } \
    memcpy(&crypto->field, &symbol, sizeof symbol); \
  } while (0)
  APKM_BIND(pwhash, "crypto_pwhash");
  APKM_BIND(init, "crypto_secretstream_xchacha20poly1305_init_pull");
  APKM_BIND(pull, "crypto_secretstream_xchacha20poly1305_pull");
#undef APKM_BIND
  return 0;
}
static int apkm_decrypt(const char *source, char *target, size_t capacity)
{
  FILE *in = open_file(source, "rb"), *out = NULL;
  unsigned char header[APKM_HEADER_SIZE], key[32], state[64];
  unsigned char *cipher = NULL, *plain = NULL;
  struct apkm_crypto crypto = {0};
  unsigned char last_tag = 0;
  char path[APK_PATH] = "apkm-XXXXXX";
  bool temp_created = false;
  int result = -1;
  if (!in)
    return apk_error("cannot open APKM %s: %s", source, strerror(errno));
  if (fread(header, 1, sizeof header, in) != sizeof header) {
    apk_error("encrypted APKM header is truncated");
    goto done;
  }
  unsigned alg = header[1];
  uint64_t ops = le64(header + 2), mem = le64(header + 10), chunk = le64(header + 18);
  if ((alg != 1 && alg != 2) || !ops || ops > 16 || !mem || mem > APKM_MAX_MEMORY ||
      !chunk || chunk > APKM_MAX_CHUNK || chunk > SIZE_MAX - 17) {
    apk_error("encrypted APKM has an invalid Argon2 header");
    goto done;
  }
  if (apkm_crypto_load(&crypto))
    goto done;
  if (crypto.pwhash(key, sizeof key, apkm_password, sizeof apkm_password - 1,
                    header + 26, ops, (size_t)mem, (int)alg)) {
    apk_error("cannot derive the APKM key");
    goto done;
  }
  if (crypto.init(state, header + 42, key)) {
    apk_error("cannot start APKM decryption");
    goto done;
  }
  size_t cipher_size = (size_t)chunk + 17;
  cipher = malloc(cipher_size);
  plain = malloc((size_t)chunk);
  if (!cipher || !plain) {
    apk_error("out of memory decrypting APKM");
    goto done;
  }
  int fd = luna_temp_mkstemp(path, sizeof path);
  if (fd < 0) {
    apk_error("cannot create an APKM temporary file: %s", strerror(errno));
    goto done;
  }
  temp_created = true;
  out = fdopen(fd, "wb");
  if (!out) {
    luna_fd_close(fd);
    apk_error("cannot open the APKM temporary file: %s", strerror(errno));
    goto done;
  }
  for (;;) {
    size_t n = fread(cipher, 1, cipher_size, in);
    if (!n)
      break;
    unsigned long long plain_length = 0;
    if (crypto.pull(state, plain, &plain_length, &last_tag, cipher, n, NULL, 0) ||
        plain_length > chunk) {
      apk_error("encrypted APKM decryption failed");
      goto done;
    }
    if (plain_length && fwrite(plain, 1, (size_t)plain_length, out) != plain_length) {
      apk_error("cannot write the decrypted APKM: %s", strerror(errno));
      goto done;
    }
  }
  if (ferror(in) || last_tag != 3) {
    apk_error("encrypted APKM stream is truncated");
    goto done;
  }
  if (fclose(out)) {
    out = NULL;
    apk_error("cannot finish the decrypted APKM: %s", strerror(errno));
    goto done;
  }
  out = NULL;
  if (snprintf(target, capacity, "%s", path) >= (int)capacity) {
    apk_error("decrypted APKM path is too long");
    goto done;
  }
  result = 0;
done:
  if (out)
    fclose(out);
  fclose(in);
  free(cipher);
  free(plain);
  if (crypto.library)
    luna_os_library_close(crypto.library);
  if (result && temp_created)
    luna_file_unlinkat(LUNA_AT_FDCWD, path, 0);
  return result;
}
/* Driver discovery is host runtime state, shared by APKs and direct modules.
 * Keep explicit driver selection intact and resolve bundled Resources too. */
static int host_driver_defaults(void)
{
#ifdef __APPLE__
  char exedir[APK_PATH], path[APK_PATH], resources[APK_PATH];
  if (luna_os_executable_path(exedir, sizeof exedir)) return 0;
  char *slash = strrchr(exedir, '/');
  if (!slash) return 0;
  *slash = 0;
  if (!path_join(resources, sizeof resources, exedir, "../Resources") &&
      directory(resources))
    (void)luna_file_realpath(resources, exedir, sizeof exedir);
  static const char *driver_manifests[] = {
    "lib/moltenvk_icd.json", ".deps/lib/moltenvk_icd.json"
  };
  for (size_t i = 0; i < sizeof driver_manifests / sizeof driver_manifests[0]; i++)
    if (!path_join(path, sizeof path, exedir, driver_manifests[i]) && exists(path))
      /* A GPU timeout (another program can cause one) otherwise loses the
       * device, and with it every later frame; MoltenVK can drop the one
       * command buffer and go on. */
      return env_default("MVK_CONFIG_RESUME_LOST_DEVICE", "1") || env_default("VK_ICD_FILENAMES", path);
#endif
  return 0;
}

static int font_defaults(const char *exedir)
{
  static const struct {
    const char *key, *file;
  } faces[] = {
    {"LUNA_FONT_REGULAR", "Inter-Regular.ttf"}, {"LUNA_FONT_BOLD", "Inter-Bold.ttf"},
    {"LUNA_FONT_ICONS", "LunaSymbols-Solid.otf"}, {"LUNA_FONT_BRANDS", "LunaSymbols-Brands.otf"},
  };
  char fonts[APK_PATH], path[APK_PATH];
  if (path_join(fonts, sizeof fonts, exedir, "fonts"))
    return -1;
  for (size_t i = 0; i < sizeof faces / sizeof faces[0]; i++)
    if (!path_join(path, sizeof path, fonts, faces[i].file) && exists(path))
      env_default(faces[i].key, path);
  static const char *cjk[] = {"NotoSansCJKjp-Regular.otf", "NotoSansCJK-Regular.ttc", "NotoSansCJKjp-Regular.ttc"};
  for (size_t i = 0; i < sizeof cjk / sizeof cjk[0]; i++)
    if (!path_join(path, sizeof path, fonts, cjk[i]) && exists(path)) {
      env_default("LUNA_FONT_CJK", path);
      break;
    }
  if (!path_join(path, sizeof path, exedir, "syslib-arm64") && directory(path))
    env_default("LUNARIA_SYSLIB_DIR", path);
  return host_driver_defaults();
}
static int keymap_resolve(const char *exedir)
{
  const char *key = getenv("LUNARIA_KEYMAP");
  if (!key || !*key || luna_streq(key, "off"))
    return 0;
  char path[APK_PATH];
  if (luna_streq(key, "genshin") || luna_streq(key, "crossworlds")) {
    char relative[128];
    snprintf(relative, sizeof relative, "keymaps/%s.conf", key);
    if (path_join(path, sizeof path, exedir, relative))
      return -1;
  } else if (absolute_path(key, path, sizeof path))
    return -1;
  if (!exists(path))
    return apk_error("cannot read keymap: %s", path);
  return env_set("LUNARIA_KEYMAP", path, true);
}
static int managed_setup(const char *inst)
{
  char managed[APK_PATH];
  if (path_join(managed, sizeof managed, inst, "assets/bin/Data/Managed"))
    return -1;
  if (!directory(managed))
    return 0;
  static const char *versions[] = {"1.0", "2.0", "4.0", "net_4_x-linux"};
  for (unsigned i = 0; i < sizeof versions / sizeof versions[0]; i++) {
    char relative[128], targetdir[APK_PATH];
    snprintf(relative, sizeof relative, "mono/%s", versions[i]);
    if (path_join(targetdir, sizeof targetdir, managed, relative) || mkdirs(targetdir))
      return -1;
    luna_directory *d = luna_directory_open(managed);
    if (!d)
      return -1;
    luna_directory_entry *e;
    int r = 0;
    while ((e = luna_directory_read(d)))
      if (suffix(e->d_name, ".dll")) {
        char source[APK_PATH], target[APK_PATH];
        if (path_join(source, sizeof source, managed, e->d_name) || path_join(target, sizeof target, targetdir, e->d_name) || materialize(source, target)) {
          r = -1;
          break;
        }
      }
    luna_directory_close(d);
    if (r)
      return -1;
  }
  char cfg[APK_PATH], dir[APK_PATH];
  if (path_join(dir, sizeof dir, inst, "mono-etc/mono") || mkdirs(dir) || path_join(cfg, sizeof cfg, dir, "config"))
    return -1;
  if (!exists(cfg)) {
    FILE *f = open_file(cfg, "wb");
    if (!f)
      return -1;
    int r = fputs("<configuration></configuration>\n", f) < 0 ? -1 : 0;
    if (fclose(f))
      r = -1;
    if (r)
      return -1;
  }
  char mono[APK_PATH];
  if (path_join(mono, sizeof mono, managed, "mono/2.0"))
    return -1;
  char search[APK_PATH * 2];
  snprintf(search, sizeof search, "%s:%s", managed, mono);
  env_set("MONO_PATH", search, true);
  env_set("MONO_CONFIG", cfg, true);
  if (path_join(dir, sizeof dir, inst, "mono-etc"))
    return -1;
  env_set("MONO_CFG_DIR", dir, true);
  if (path_join(cfg, sizeof cfg, managed, "mono/config"))
    return -1;
  if (!exists(cfg)) {
    FILE *f = open_file(cfg, "wb");
    if (!f)
      return -1;
    fputs("<configuration/>\n", f);
    if (fclose(f))
      return -1;
  }
  return 0;
}
static uint64_t hash_bytes(uint64_t h, const void *bytes, size_t n)
{
  const unsigned char *p = bytes;
  for (size_t i = 0; i < n; i++) {
    h ^= p[i];
    h *= UINT64_C(1099511628211);
  }
  return h;
}
static int obb_find(const char *dir, const char *pkg, const char *kind, char *out, size_t cap)
{
  luna_directory *d = luna_directory_open(dir);
  if (!d)
    return errno == ENOENT ? 0 : -1;
  char ending[300];
  snprintf(ending, sizeof ending, ".%s.obb", pkg);
  luna_directory_entry *e;
  int r = 0;
  while ((e = luna_directory_read(d)))
    if (!strncmp(e->d_name, kind, strlen(kind)) && suffix(e->d_name, ending)) {
      r = path_join(out, cap, dir, e->d_name);
      break;
    }
  luna_directory_close(d);
  return r;
}
static int obb_alias(const char *source, const char *dir, const char *name)
{
  char path[APK_PATH];
  if (path_join(path, sizeof path, dir, name) || mkdirs(dir))
    return -1;
  luna_file_info a, b;
  if (!luna_file_infoat(LUNA_AT_FDCWD, source, &a, 0) && !luna_file_infoat(LUNA_AT_FDCWD, path, &b, 0) && a.inode == b.inode && a.device == b.device)
    return 0;
  /* A cache may have been evicted; replace a dangling alias as well. */
  if (!luna_file_infoat(LUNA_AT_FDCWD, path, &b, LUNA_AT_NOFOLLOW) &&
      luna_file_unlinkat(LUNA_AT_FDCWD, path, 0))
    return -1;
  /* Expansion archives are immutable package resources. Prefer sharing the
   * original over copying gigabytes into every guest-visible OBB alias. */
  if (!luna_file_link(source, path) || !luna_symlink_create(source, path))
    return 0;
  return copy_file(source, path);
}
static int obb_setup(const char *input, const char *container, const char *inst, const char *package)
{
  char beside[APK_PATH];
  if (copy_text(beside, sizeof beside, input))
    return -1;
  char *slash = strrchr(beside, '/');
  if (slash)
    * slash = 0;
  else
    strcpy(beside, ".");
  const char *kinds[] = {"main.", "patch."}, *keys[] = {"ANDROID_OBB_MAIN", "ANDROID_OBB_PATCH"};
  for (unsigned i = 0; i < 2; i++) {
    char source[APK_PATH] = "", packed[APK_PATH];
    if (!*env_value(keys[i], "")) {
      if (obb_find(beside, package, kinds[i], source, sizeof source))
        return -1;
      if (!*source && container && *container) {
        if (obb_find(container, package, kinds[i], source, sizeof source))
          return -1;
        char relative[512], d[APK_PATH];
        snprintf(relative, sizeof relative, "Android/obb/%s", package);
        if (!*source && (!path_join(d, sizeof d, container, relative)) && obb_find(d, package, kinds[i], source, sizeof source))
          return -1;
      }
      if (!*source) {
        if (path_join(packed, sizeof packed, inst, i ? "assets/patch.obb.png" : "assets/main.obb.png"))
          return -1;
        if (exists(packed))
          strcpy(source, packed);
      }
      if (*source && env_set(keys[i], source, true))
        return -1;
    }
    const char *file = env_value(keys[i], "");
    if (!*file)
      continue;
    char name[512], external[APK_PATH], relative[512];
    snprintf(name, sizeof name, "%s1.%s.obb", kinds[i], package);
    if (obb_alias(file, getenv("ANDROID_EXTERNAL_OBB_DIR"), name))
      return -1;
    snprintf(relative, sizeof relative, "Android/obb/%s", package);
    if (path_join(external, sizeof external, getenv("ANDROID_EXTERNAL_FILES_DIR"), relative) || obb_alias(file, external, name))
      return -1;
    const char *base = strrchr(file, '/');
    base = base ? base + 1 : file;
    if (obb_alias(file, getenv("ANDROID_EXTERNAL_OBB_DIR"), base) || obb_alias(file, external, base))
      return -1;
  }
  return 0;
}
static const struct lunaria_device *apk_device_find(const char *name)
{
  for (const struct lunaria_device *const *dev = lunaria_device_list(); *dev; ++dev)
    if (!strcasecmp(name, (*dev)->key)) return *dev;
  return NULL;
}

static void apk_help(void)
{
  puts("Usage: lunaria [--config FILE] [--data-root DIR] [--device NAME] [--profile NAME] [--fullscreen] APP.apk|APP.apkm|APP.aab|APP.xapk|APP.apks\n"
       "       lunaria --list-devices\n"
       "       lunaria [--list-profiles | --choose-profile | --prepare-profile | --install-only] APP.apk\n"
       "       lunaria --install APP.apk|APP.xapk|APP.apks|APP.apkm\n"
       "       lunaria [--profile NAME | --choose-profile] PACKAGE\n"
       "       lunaria [--list-installed | --create-shortcut PACKAGE | --uninstall [--delete-data] PACKAGE]\n"
       "       lunaria --install-system APP.apk\n"
       "       lunaria --google-services [--data-root DIR]\n"
       "       lunaria MODULE.so\n\n"
       "--install keeps the application in system/packages; PACKAGE (e.g. com.example.game) then\n"
       "starts it without the file, as does its icon when lunaria is started without arguments.\n"
       "Opening a file only unpacks it in cache/packages (--install-only stops there). Application\n"
       "data persists in data/ either way, and --uninstall keeps it unless --delete-data is given.\n"
       "Environment settings override lunaria.conf; command-line options override both.");
}
/* ---- lunaria.conf: where it lives, and its common (outside any [package]) part */

/* An explicit LUNARIA_CONF wins.  Otherwise it is lunaria.conf in the startup
 * directory -- except for a macOS .app, which Finder starts from "/", where no
 * one's settings can live: that one keeps it in the user's Application
 * Support, next to nothing else of ours. */
static int conf_default_path(char *out, size_t cap)
{
  const char *given = getenv("LUNARIA_CONF");
  char cwd[APK_PATH];
  if (given && *given)
    return absolute_path(given, out, cap);
#ifdef __APPLE__
  char exe[APK_PATH];
  const char *home = getenv("HOME");
  if (home && *home && !luna_os_executable_path(exe, sizeof exe) && strstr(exe, ".app/Contents/")) {
    char dir[APK_PATH];
    if (path_join(dir, sizeof dir, home, "Library/Application Support/Lunaria") || mkdirs(dir))
      return -1;
    return path_join(out, cap, dir, "lunaria.conf");
  }
#endif
  if (!apk_getcwd(cwd, sizeof cwd))
    return -1;
  return path_join(out, cap, cwd, "lunaria.conf");
}

/* The line's key when it is an active `LUNARIA_*=value` line, else NULL. */
static char *conf_line_key(char *line, char **value)
{
  char *p = trim(line);
  if (*p == '#' || *p == '[' || !*p)
    return NULL;
  char *eq = strchr(p, '=');
  if (!eq)
    return NULL;
  *eq = 0;
  *value = trim(eq + 1);
  return trim(p);
}

/* The value of `key` in the common part of the file or, given a package, in
 * that package's own; or "" */
static void conf_get(const char *path, const char *package, const char *key, char *out, size_t cap)
{
  out[0] = 0;
  FILE *f = open_file(path, "rb");
  if (!f)
    return;
  char line[APK_META];
  bool match = !package;
  while (fgets(line, sizeof line, f)) {
    char *p = trim(line), *value = NULL;
    if (*p == '[') {
      if (!package) break;
      size_t n = strlen(p);
      if (p[n - 1] == ']') p[n - 1] = 0;
      match = !strcmp(trim(p + 1), package);
      continue;
    }
    if (!match) continue;
    char *k = conf_line_key(line, &value);
    if (k && !strcmp(k, key)) {
      size_t n = strlen(value);
      if (n >= 2 && ((value[0] == '"' && value[n - 1] == '"') || (value[0] == '\'' && value[n - 1] == '\''))) {
        value[n - 1] = 0;
        value++;
      }
      if (strlen(value) < cap)
        strcpy(out, value);
      break;
    }
  }
  fclose(f);
}

struct conf_change {
  const char *key, *value;
  size_t line;
};

/* Locate the last common definition of each changed key, then stream the
 * file to its replacement. Missing keys go before the first package block. */
static int conf_save(const char *path, struct conf_change *changes, size_t count)
{
  if (!count) return 0;
  char temp[APK_PATH], line[APK_META];
  if (snprintf(temp, sizeof temp, "%s.tmp", path) >= (int)sizeof temp)
    return apk_error("configuration path too long");
  FILE *in = open_file(path, "rb");
  if (!in && errno != ENOENT) return apk_error("cannot read %s: %s", path, strerror(errno));
  size_t section = 0;
  while (in && fgets(line, sizeof line, in)) {
    if (*trim(line) == '[') break;
    char *value, *key = conf_line_key(line, &value);
    if (key)
      for (size_t i = 0; i < count; ++i)
        if (!strcmp(key, changes[i].key)) changes[i].line = section;
    ++section;
  }
  if (in && (ferror(in) || seek_file(in, 0))) {
    fclose(in);
    return apk_error("cannot read %s", path);
  }
  FILE *out = open_file(temp, "wb");
  if (!out) {
    if (in) fclose(in);
    return apk_error("cannot create %s", temp);
  }
  for (size_t n = 0; ; ++n) {
    bool replace = false;
    if (n <= section) {
      for (size_t i = 0; i < count; ++i) {
        const struct conf_change *c = &changes[i];
        if (c->line != n && !(n == section && c->line == SIZE_MAX)) continue;
        if (*c->value) fprintf(out, "%s=%s\n", c->key, c->value);
        replace = n < section;
      }
    }
    if (!in || !fgets(line, sizeof line, in)) break;
    if (!replace) {
      size_t len = strlen(line);
      while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) --len;
      fprintf(out, "%.*s\n", (int)len, line);
    }
  }
  bool failed = (in && ferror(in)) || ferror(out);
  if (in) fclose(in);
  if (fclose(out) || failed || luna_file_rename(temp, path)) {
    remove(temp);
    return apk_error("cannot save %s: %s", path, strerror(errno));
  }
  return 0;
}

/* Publish the active guest properties as the default JSON identity. Explicit
 * LUNARIA_PIF_<FIELD> values and LUNARIA_PIF=0 still take precedence. */
static int pif_publish(const char *root)
{
  static const struct { const char *key, *property; } f[] = {
    {"PRODUCT", "ro.product.name"},
    {"DEVICE", "ro.product.device"},
    {"MANUFACTURER", "ro.product.manufacturer"},
    {"BRAND", "ro.product.brand"},
    {"MODEL", "ro.product.model"},
    {"FINGERPRINT", "ro.build.fingerprint"},
    {"SECURITY_PATCH", "ro.build.version.security_patch"},
    {"FIRST_API_LEVEL", "ro.product.first_api_level"},
  };
  const char *on = getenv("LUNARIA_PIF");
  if (on && *on && !strcmp(on, "0")) return 0;
  char dir[APK_PATH], path[APK_PATH], temp[APK_PATH];
  if (path_join(dir, sizeof dir, root, "data/adb") || mkdirs(dir) ||
      path_join(path, sizeof path, dir, "pif.json") ||
      path_join(temp, sizeof temp, dir, ".pif-XXXXXX")) return -1;
  int fd = luna_file_mkstemp(temp);
  if (fd < 0) return -1;
  FILE *out = fdopen(fd, "wb");
  if (!out) {
    int error = errno;
    luna_fd_close(fd);
    luna_file_unlink(temp);
    errno = error;
    return -1;
  }
  fputs("{\n", out);
  for (size_t i = 0; i < sizeof f / sizeof f[0]; i++) {
    char var[64];
    snprintf(var, sizeof var, "LUNARIA_PIF_%s", f[i].key);
    const char *v = env_value(var, lunaria_android_property(f[i].property));
    fprintf(out, "  \"%s\": \"", f[i].key);
    for (const char *c = v; *c; c++) {   /* JSON string escaping */
      if (*c == '"' || *c == '\\') fprintf(out, "\\%c", *c);
      else if ((unsigned char)*c < 0x20) fprintf(out, "\\u%04x", *c);
      else fputc(*c, out);
    }
    fprintf(out, "\"%s\n", i + 1 < sizeof f / sizeof f[0] ? "," : "");
  }
  fputs("}\n", out);
  int error = ferror(out) ? errno : 0;
  if (fclose(out) && !error) error = errno;
  if (!error && luna_file_rename(temp, path)) error = errno;
  if (error) {
    luna_file_unlink(temp);
    errno = error;
    return -1;
  }
  return 0;
}

/* ---- installed applications --------------------------------------------- *
 * <data root>/system/packages/<package>/ is what /data/app/<package>/ is on a
 * device: the base APK, its splits and expansion files, kept until the package
 * is uninstalled.  The Play Store's sessions and --install both commit here.
 * Names starting with a dot are ours:
 *   .install-source  the installer's package, then the base's file name
 *   .launcher        what the launch screen shows (see installed_display)
 *   .icon.png        the icon, drawn once
 *   .last-profile    the profile it was last started with */

static int installed_dir(const char *root, const char *package, char *out, size_t cap)
{
  char rel[512];
  if (!root || !*root || !package || !package_valid(package)) return -1;
  snprintf(rel, sizeof rel, "system/packages/%s", package);
  return path_join(out, cap, root, rel);
}

/* Session file names are opaque: a split can lack an .apk suffix, while a .dm
 * (dex metadata) or an .obb may itself be a ZIP without being an APK. */
static bool installed_apk_file(const char *dir, const char *name, char *path, size_t cap)
{
  return name[0] != '.' && !suffix(name, ".dm") && !suffix(name, ".obb") &&
         !path_join(path, cap, dir, name) && zip_signature(path);
}

/* The APKs installed next to `base`, when it is an installed package's. */
static int installed_apks(const char *root, const char *package, const char *base,
                          char ***files, size_t *count, uint64_t *hash)
{
  char dir[APK_PATH], logical[APK_PATH];
  if (installed_dir(root, package, logical, sizeof logical) ||
      !luna_file_realpath(logical, dir, sizeof dir)) return 0;
  const size_t n = strlen(dir);
  if (strncmp(base, dir, n) || base[n] != '/' || strchr(base + n + 1, '/')) return 0;
  luna_directory *d = luna_directory_open(dir);
  if (!d) return -1;
  size_t capacity = 0;
  int result = -1;
  for (luna_directory_entry *e; (e = luna_directory_read(d));) {
    char path[APK_PATH];
    if (installed_apk_file(dir, e->d_name, path, sizeof path) &&
        append_name(files, count, &capacity, path)) goto done;
  }
  if (!*count) goto done;
  qsort(*files, *count, sizeof **files, compare_names);
  for (size_t i = 0; i < *count; ++i) {
    luna_file_info info;
    const char *path = (*files)[i];
    if (luna_file_infoat(LUNA_AT_FDCWD, path, &info, 0)) goto done;
    *hash = hash_bytes(*hash, path, strlen(path));
    *hash = hash_bytes(*hash, &info.size, sizeof info.size);
    *hash = hash_bytes(*hash, &info.modified, sizeof info.modified);
  }
  result = 0;
done:
  luna_directory_close(d);
  return result;
}

/* Identifies one archive's extracted view in the package cache. */
static int archive_cache_hash(const char *input, uint64_t *hash)
{
  luna_file_info info;
  if (luna_file_infoat(LUNA_AT_FDCWD, input, &info, 0)) return -1;
  *hash = hash_bytes(UINT64_C(14695981039346656037), input, strlen(input));
  *hash = hash_bytes(*hash, &info.size, sizeof info.size);
  *hash = hash_bytes(*hash, &info.modified, sizeof info.modified);
  return 0;
}
static int package_cache_dir(const char *root, uint64_t hash, char *out, size_t cap)
{
  char cache_root[APK_PATH], key[64];
  const char *configured = getenv("LUNARIA_CACHE_DIR");
  if (configured && *configured ? absolute_path(configured, cache_root, sizeof cache_root) :
      path_join(cache_root, sizeof cache_root, root, "cache/packages")) return -1;
  snprintf(key, sizeof key, "native-v1-%016" PRIx64, hash);
  return path_join(out, cap, cache_root, key);
}

/* Deletes a tree; a link inside it is removed, never followed. */
static int remove_tree(const char *path)
{
  luna_file_info info;
  if (luna_file_infoat(LUNA_AT_FDCWD, path, &info, LUNA_AT_NOFOLLOW)) return errno == ENOENT ? 0 : -1;
  if ((info.mode & 0170000) != 0040000) return luna_file_unlinkat(LUNA_AT_FDCWD, path, 0);
  luna_directory *d = luna_directory_open(path);
  if (!d) return -1;
  char **names = NULL;
  size_t count = 0, capacity = 0;
  int result = 0;
  for (luna_directory_entry *e; !result && (e = luna_directory_read(d));)
    if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) result = append_name(&names, &count, &capacity, e->d_name);
  luna_directory_close(d);
  for (size_t i = 0; i < count; ++i) {
    char child[APK_PATH];
    if (path_join(child, sizeof child, path, names[i]) || remove_tree(child)) result = -1;
    free(names[i]);
  }
  free(names);
  return luna_file_unlinkat(LUNA_AT_FDCWD, path, LUNA_AT_REMOVEDIR) ? -1 : result;
}

static int text_file_write(const char *dir, const char *name, const char *text)
{
  char path[APK_PATH], temp[APK_PATH];
  if (path_join(path, sizeof path, dir, name) ||
      snprintf(temp, sizeof temp, "%s.new", path) >= (int)sizeof temp) return -1;
  FILE *f = open_file(temp, "wb");
  if (!f) return -1;
  int failed = fputs(text, f) < 0;
  if (fclose(f)) failed = 1;
  if (failed || luna_file_rename(temp, path)) {
    luna_file_unlink(temp);
    return -1;
  }
  return 0;
}
/* Line `index` of a small file, or -1. */
static int text_file_line(const char *dir, const char *name, unsigned index, char *out, size_t cap)
{
  char path[APK_PATH];
  if (path_join(path, sizeof path, dir, name)) return -1;
  FILE *f = open_file(path, "rb");
  if (!f) return -1;
  /* An earlier line may be longer than what this one is read into. */
  for (int c = 0; index && c != EOF;) if ((c = getc(f)) == '\n') --index;
  const bool found = !index && fgets(out, (int)cap, f);
  fclose(f);
  if (!found) return -1;
  out[strcspn(out, "\r\n")] = 0;
  return 0;
}

/* The APKs in a directory, by what their manifests say they are. */
struct package_apk { char *path, *split; };
struct package_set {
  struct package_apk *apks;
  size_t count, base;             /* base == count: none */
  char package[256];
  uint64_t version;
};
static void package_set_free(struct package_set *set)
{
  for (size_t i = 0; i < set->count; ++i) {
    free(set->apks[i].path);
    free(set->apks[i].split);
  }
  free(set->apks);
  memset(set, 0, sizeof *set);
}
static int package_set_read(const char *dir, struct package_set *set)
{
  memset(set, 0, sizeof *set);
  struct manifest *m = calloc(1, sizeof *m);
  luna_directory *d = luna_directory_open(dir);
  int result = -1;
  size_t base = SIZE_MAX;
  if (!m || !d) goto done;
  for (luna_directory_entry *e; (e = luna_directory_read(d));) {
    char path[APK_PATH];
    if (!installed_apk_file(dir, e->d_name, path, sizeof path)) continue;
    if (manifest_path(path, m)) goto done;
    const uint64_t version = strtoull(m->version_code, NULL, 10);
    if (set->count && strcmp(set->package, m->package)) {
      apk_error("INSTALL_FAILED_INVALID_APK: %s belongs to %s, not to %s", e->d_name, m->package, set->package);
      goto done;
    }
    if (set->count && set->version != version) {
      apk_error("INSTALL_FAILED_INVALID_APK: %s has another versionCode", e->d_name);
      goto done;
    }
    for (size_t i = 0; i < set->count; ++i)
      if (!strcmp(set->apks[i].split, m->split)) {
        apk_error(*m->split ? "INSTALL_FAILED_INVALID_APK: split %s is there twice" :
                  "INSTALL_FAILED_INVALID_APK: more than one base APK%s", m->split);
        goto done;
      }
    struct package_apk *grown = realloc(set->apks, (set->count + 1) * sizeof *grown);
    if (!grown) goto done;
    set->apks = grown;
    struct package_apk *apk = &grown[set->count];
    apk->path = strdup(path);
    apk->split = strdup(m->split);
    if (!*m->split) base = set->count;
    ++set->count;
    if (!apk->path || !apk->split) goto done;
    strcpy(set->package, m->package);
    set->version = version;
  }
  set->base = base == SIZE_MAX ? set->count : base;
  result = 0;
done:
  if (d) luna_directory_close(d);
  manifest_free(m);
  if (result) package_set_free(set);
  return result;
}

int luna_apk_installed_base(const char *root, const char *package, char *out, size_t cap)
{
  char dir[APK_PATH], name[256];
  if (installed_dir(root, package, dir, sizeof dir) || !directory(dir)) return -1;
  if (!text_file_line(dir, ".install-source", 1, name, sizeof name) &&
      !strpbrk(name, "/\\") && installed_apk_file(dir, name, out, cap)) return 0;
  /* Not committed by us: the manifests still tell which one is the base. */
  struct package_set set;
  if (package_set_read(dir, &set)) return -1;
  int result = set.base < set.count && !strcmp(set.package, package) ?
               copy_text(out, cap, set.apks[set.base].path) : -1;
  package_set_free(&set);
  return result;
}

/* Every installed application's package name, sorted. Google's own packages
 * belong to the system image instead (--install-system). */
static int installed_names(const char *root, char ***names, size_t *count)
{
  char dir[APK_PATH], path[APK_PATH];
  size_t capacity = 0;
  *names = NULL;
  *count = 0;
  if (path_join(dir, sizeof dir, root, "system/packages")) return -1;
  luna_directory *d = luna_directory_open(dir);
  if (!d) return errno == ENOENT ? 0 : -1;
  int result = 0;
  for (luna_directory_entry *e; !result && (e = luna_directory_read(d));)
    if (package_valid(e->d_name) && !google_package_path(e->d_name) &&
        !path_join(path, sizeof path, dir, e->d_name) && directory(path))
      result = append_name(names, count, &capacity, e->d_name);
  luna_directory_close(d);
  if (*count) qsort(*names, *count, sizeof **names, compare_names);
  return result;
}
int luna_apk_installed_each(const char *root, void (*visit)(const char *, const char *, void *), void *context)
{
  char **names;
  size_t count;
  char base[APK_PATH];
  if (!root || !*root) return 0;
  const int result = installed_names(root, &names, &count);
  for (size_t i = 0; i < count; ++i) {
    if (!luna_apk_installed_base(root, names[i], base, sizeof base)) visit(names[i], base, context);
    free(names[i]);
  }
  free(names);
  return result;
}

/* A started application holds one lock per package and profile for as long as
 * it lives, so that it is neither uninstalled nor opened twice meanwhile. */
static int running_lock(const char *root, const char *package, const char *profile)
{
  char dir[APK_PATH], path[APK_PATH], name[384];
  snprintf(name, sizeof name, "%s@%s", package, profile);
  if (path_join(dir, sizeof dir, root, "system/running") || mkdirs(dir) ||
      path_join(path, sizeof path, dir, name)) return -1;
  int fd = luna_file_open(path, O_RDWR | O_CREAT | LUNA_FILE_CLOEXEC, 0600);
  if (fd < 0) return -1;
  if (luna_file_lock(fd, 0, 1, 0, 1, 0)) {
    luna_fd_close(fd);
    errno = EBUSY;
    return -1;
  }
  return fd;
}
static bool package_running(const char *root, const char *package)
{
  char dir[APK_PATH];
  const size_t n = strlen(package);
  bool running = false;
  if (path_join(dir, sizeof dir, root, "system/running")) return false;
  luna_directory *d = luna_directory_open(dir);
  if (!d) return false;
  for (luna_directory_entry *e; !running && (e = luna_directory_read(d));) {
    if (strncmp(e->d_name, package, n) || e->d_name[n] != '@') continue;
    int fd = running_lock(root, package, e->d_name + n + 1);
    if (fd >= 0) luna_fd_close(fd);
    else running = errno == EBUSY;
  }
  luna_directory_close(d);
  return running;
}

/* The extracted view of an installed version is of no use to the next one. */
static void installed_cache_remove(const char *root, const char *package)
{
  char base[APK_PATH], real[APK_PATH], cache[APK_PATH], **files = NULL;
  size_t count = 0;
  uint64_t hash;
  if (!luna_apk_installed_base(root, package, base, sizeof base) &&
      luna_file_realpath(base, real, sizeof real) && !archive_cache_hash(real, &hash) &&
      !installed_apks(root, package, real, &files, &count, &hash) && count &&
      !package_cache_dir(root, hash, cache, sizeof cache)) (void)remove_tree(cache);
  for (size_t i = 0; i < count; ++i) free(files[i]);
  free(files);
}

static int install_link(const char *source, const char *target)
{
  return luna_file_link(source, target) ? copy_file(source, target) : 0;
}
/* An update without expansion files keeps the ones already there, kind by kind. */
static int install_keep_obb(const char *installed, const char *staging, const char *package)
{
  static const char *const kinds[] = {"main.", "patch."};
  for (unsigned i = 0; i < 2; ++i) {
    char have[APK_PATH] = "", old[APK_PATH] = "", target[APK_PATH];
    if (obb_find(staging, package, kinds[i], have, sizeof have) ||
        (!*have && obb_find(installed, package, kinds[i], old, sizeof old))) return -1;
    if (*old && (path_join(target, sizeof target, staging, strrchr(old, '/') + 1) || install_link(old, target))) return -1;
  }
  return 0;
}

/* Turns `staging` into the installed package, or leaves what was installed
 * untouched. `staging` must be on the data root's volume; it is consumed on
 * success. A full install replaces every APK; `inherit` adds to or replaces
 * single splits. `package` may be empty and is then filled in. */
int luna_apk_install_commit(const char *root, const char *staging, char *package, size_t package_cap,
                            const char *installer, int inherit, char *message, size_t cap)
{
  char target[APK_PATH], packages[APK_PATH], old[APK_PATH], base[APK_PATH] = "", text[1024], profile[128];
  struct package_set set = {0}, before = {0};
  int status = LUNA_INSTALL_INVALID;
  last_error[0] = 0;
  if (package_set_read(staging, &set)) goto done;
  if (!set.count || (!inherit && set.base == set.count)) {
    apk_error("INSTALL_FAILED_INVALID_APK: no %sAPK was staged", set.count ? "base " : "");
    goto done;
  }
  if (*package && strcmp(package, set.package)) {
    apk_error("INSTALL_FAILED_INVALID_APK: the APK is %s, not %s", set.package, package);
    goto done;
  }
  if (copy_text(package, package_cap, set.package)) goto done;
  if (google_package_path(package)) {
    apk_error("INSTALL_FAILED_INVALID_APK: %s is a system package; use --install-system", package);
    goto done;
  }
  if (installed_dir(root, package, target, sizeof target) ||
      path_join(packages, sizeof packages, root, "system/packages") ||
      snprintf(old, sizeof old, "%s/.old-%s", packages, package) >= (int)sizeof old) goto done;
  status = LUNA_INSTALL_STORAGE;
  if (mkdirs(packages)) goto done;
  /* Interrupted between the two renames below: the previous version is complete. */
  if (!exists(target) && directory(old) && luna_file_rename(old, target)) goto done;
  if (remove_tree(old)) goto done;

  const bool update = !luna_apk_installed_base(root, package, base, sizeof base);
  status = LUNA_INSTALL_INVALID;
  if (inherit && !update) {
    apk_error("INSTALL_FAILED_INVALID_APK: %s is not installed, and the session has no base APK", package);
    goto done;
  }
  if (update) {
    if (package_set_read(target, &before)) goto done;
    const unsigned sdk = (unsigned)lunaria_sdk_int();
    if (!dvm_apk_same_signer(base, set.apks[set.base < set.count ? set.base : 0].path, sdk)) {
      status = LUNA_INSTALL_CONFLICT;
      apk_error("INSTALL_FAILED_UPDATE_INCOMPATIBLE: %s is installed with another signature; uninstall it first", package);
      goto done;
    }
    if (set.version < before.version) {
      status = LUNA_INSTALL_CONFLICT;
      apk_error("INSTALL_FAILED_VERSION_DOWNGRADE: version %" PRIu64 " of %s is installed, this is %" PRIu64,
                before.version, package, set.version);
      goto done;
    }
    status = LUNA_INSTALL_STORAGE;
    for (size_t i = 0; inherit && i < before.count; ++i) {
      bool replaced = false;
      for (size_t k = 0; k < set.count; ++k) replaced |= !strcmp(before.apks[i].split, set.apks[k].split);
      char kept[APK_PATH], name[APK_PATH];
      const char *leaf = strrchr(before.apks[i].path, '/') + 1;
      if (replaced) continue;
      if (path_join(kept, sizeof kept, staging, leaf)) goto done;
      if (exists(kept) && (snprintf(name, sizeof name, "kept-%zu-%s", i, leaf) >= (int)sizeof name ||
                           path_join(kept, sizeof kept, staging, name))) goto done;
      if (install_link(before.apks[i].path, kept)) goto done;
    }
    if (inherit) {
      package_set_free(&set);
      status = LUNA_INSTALL_INVALID;
      if (package_set_read(staging, &set)) goto done;
      status = LUNA_INSTALL_STORAGE;
    }
    if (install_keep_obb(target, staging, package) ||
        (!text_file_line(target, ".last-profile", 0, profile, sizeof profile) &&
         text_file_write(staging, ".last-profile", profile))) goto done;
    installed_cache_remove(root, package);
  }
  status = LUNA_INSTALL_STORAGE;
  if (set.base == set.count) goto done;
  const char *name = strrchr(set.apks[set.base].path, '/') + 1;
  if (snprintf(text, sizeof text, "%s\n%s\n", installer && *installer ? installer : "lunaria", name) >= (int)sizeof text ||
      text_file_write(staging, ".install-source", text) ||
      (directory(target) && luna_file_rename(target, old))) goto done;
  if (luna_file_rename(staging, target)) {
    const int error = errno;
    if (directory(old)) (void)luna_file_rename(old, target);
    errno = error;
    goto done;
  }
  (void)remove_tree(old);
  status = LUNA_INSTALL_SUCCESS;
done:
  if (status == LUNA_INSTALL_STORAGE && !*last_error)
    apk_error("INSTALL_FAILED_MEDIA_UNAVAILABLE: cannot store %s: %s", package, strerror(errno));
  if (status && !*last_error) apk_error("INSTALL_FAILED_INVALID_APK: the session cannot be read");
  snprintf(message, cap, "%s", status ? last_error : "INSTALL_SUCCEEDED");
  package_set_free(&set);
  package_set_free(&before);
  return status;
}

/* Installs a package file: an APK, or a container of splits and OBBs. */
static int package_install_file(const char *root, const char *argument, char *package, size_t package_cap)
{
  char input[APK_PATH], decrypted[APK_PATH] = "", packages[APK_PATH], staging[APK_PATH], target[APK_PATH], message[APK_PATH];
  struct zip archive = {0};
  int result = -1;
  package[0] = 0;
  if (!luna_file_realpath(argument, input, sizeof input)) return apk_error("cannot open %s: %s", argument, strerror(errno));
  if (path_join(packages, sizeof packages, root, "system/packages") || mkdirs(packages) ||
      path_join(staging, sizeof staging, packages, ".staging-XXXXXX") || !luna_file_mkdtemp(staging))
    return apk_error("cannot write to %s/system/packages: %s", root, strerror(errno));
  fprintf(stderr, "[apk] Installing %s\n", input);
  const char *source = input;
  if (suffix(input, ".apkm") && !zip_signature(input)) {
    if (apkm_decrypt(input, decrypted, sizeof decrypted)) goto done;
    source = decrypted;
  }
  if (zip_open(&archive, source)) goto done;
  if (archive.bundle_manifest) {
    apk_error("an App Bundle (.aab) cannot be installed; open it directly instead");
    goto done;
  }
  if (archive.manifest) {
    zip_close(&archive);
    if (path_join(target, sizeof target, staging, "base.apk")) goto done;
    if (install_link(source, target)) {
      if (!luna_launcher_cancelled()) apk_error("cannot copy %s: %s", source, strerror(errno));
      goto done;
    }
  } else {
    struct extraction_progress progress = {0};
    for (int copy = 0; copy < 2; ++copy)
      for (size_t i = 0; i < archive.count; ++i) {
        const struct zip_entry *e = archive.entries + i;
        size_t length;
        const char *leaf = zip_safe_leaf(e->name, &length);
        if (!leaf || e->symlink) {
          apk_error("invalid archive path: %s", e->name);
          goto done;
        }
        if (leaf[0] == '.' || (!suffix(leaf, ".apk") && !suffix(leaf, ".obb"))) continue;
        if (!copy) {
          progress.total += e->size;
          ++progress.count;
          continue;
        }
        progress.name = leaf;
        if (path_join(target, sizeof target, staging, leaf)) goto done;
        if (exists(target)) {
          apk_error("the archive holds %s twice", leaf);
          goto done;
        }
        if (zip_write_path(&archive, e, target, &progress)) goto done;
        ++progress.files;
        extraction_report(&progress, true);
      }
  }
  result = luna_apk_install_commit(root, staging, package, package_cap, "lunaria", 0, message, sizeof message) ? -1 : 0;
  if (!result) fprintf(stderr, "[apk] installed %s in %s\n", package, root);
done:
  zip_close(&archive);
  if (*decrypted) luna_file_unlink(decrypted);
  if (result) (void)remove_tree(staging);
  return result;
}

/* ---- what the launch screen shows of an installed application ---- */

/* The device's language and country, as arm_exec_device_locale() derives them;
 * that one cannot be asked before the package's configuration is loaded. */
static void display_language(char out[5])
{
  static const char *const keys[] = {"LUNARIA_LOCALE", "LC_ALL", "LC_MESSAGES", "LANG"};
  memcpy(out, "jaJP", 5);
  for (size_t i = 0; i < sizeof keys / sizeof keys[0]; ++i) {
    const char *s = getenv(keys[i]);
    if (!s || !isalpha((unsigned char)s[0]) || !isalpha((unsigned char)s[1]) || luna_streq(s, "C") ||
        !strncmp(s, "POSIX", 5)) continue;
    const bool region = (s[2] == '_' || s[2] == '-') && isalpha((unsigned char)s[3]) && isalpha((unsigned char)s[4]);
    out[0] = (char)tolower((unsigned char)s[0]);
    out[1] = (char)tolower((unsigned char)s[1]);
    out[2] = (char)toupper((unsigned char)s[region ? 3 : 0]);
    out[3] = (char)toupper((unsigned char)s[region ? 4 : 1]);
    return;
  }
}

/* A package's resources are spread over its base and configuration splits. */
struct package_resources {
  struct zip *zips;
  struct manifest_resources *tables;
  size_t count;
};
static const char *package_resource(struct package_resources *r, uint32_t id, struct registered_value *best, size_t *owner)
{
  const char *text = NULL;
  bool found = false;
  for (size_t i = 0; i < r->count; ++i) {
    struct registered_value v = {0};
    if (!manifest_resource_value(&r->tables[i], id, &v) || (found && v.score <= best->score)) continue;
    if (v.type == 3 && (v.data >= r->tables[i].pool.count || !(text = axml_string(&r->tables[i].pool, v.data)))) continue;
    if (v.type != 3) text = NULL;
    *best = v;
    *owner = i;
    found = true;
  }
  return found ? (text ? text : "") : NULL;
}

enum { ICON_SIZE = 256 };   /* a size both .ico and .icns know */
/* Paints an image scaled to `size` and centred; `size` beyond ICON_SIZE crops. */
static void icon_paint(unsigned char *icon, const unsigned char *image, int w, int h, int size)
{
  const int offset = (size - ICON_SIZE) / 2;
  for (int y = 0; y < ICON_SIZE; ++y)
    for (int x = 0; x < ICON_SIZE; ++x) {
      /* Average what the pixel covers, at least a 2x2 bilinear sample. */
      const double sx = (double)w / size, sy = (double)h / size;
      const double rx = sx > 1 ? sx / 2 : .5, ry = sy > 1 ? sy / 2 : .5;
      const double cx = (x + offset + .5) * sx, cy = (y + offset + .5) * sy;
      double sum[4] = {0}, weight = 0;
      for (int py = (int)(cy - ry); py < cy + ry; ++py)
        for (int px = (int)(cx - rx); px < cx + rx; ++px) {
          const double left = px > cx - rx ? px : cx - rx, right = px + 1 < cx + rx ? px + 1 : cx + rx;
          const double top = py > cy - ry ? py : cy - ry, bottom = py + 1 < cy + ry ? py + 1 : cy + ry;
          if (right <= left || bottom <= top) continue;
          const int ix = px < 0 ? 0 : px >= w ? w - 1 : px, iy = py < 0 ? 0 : py >= h ? h - 1 : py;
          const unsigned char *p = image + ((size_t)iy * w + ix) * 4;
          const double area = (right - left) * (bottom - top);
          for (int c = 0; c < 3; ++c) sum[c] += area * p[c] * p[3];
          sum[3] += area * p[3];
          weight += area;
        }
      if (sum[3] <= 0 || weight <= 0) continue;
      unsigned char *d = icon + ((size_t)y * ICON_SIZE + x) * 4;
      const double a = sum[3] / weight / 255, under = d[3] / 255.0 * (1 - a), total = a + under;
      for (int c = 0; c < 3; ++c) d[c] = (unsigned char)((sum[c] / sum[3] * a + d[c] * under) / total + .5);
      d[3] = (unsigned char)(total * 255 + .5);
    }
}
/* <adaptive-icon>'s two drawables, as resource ids (0: none or inline). */
static bool adaptive_icon_layers(const unsigned char *xml, size_t size, uint32_t layers[2])
{
  struct axml pool = {0};
  bool adaptive = false;
  layers[0] = layers[1] = 0;
  if (size < 8 || le16(xml) != 3 || le32(xml + 4) > size) return false;
  size = le32(xml + 4);
  for (size_t at = le16(xml + 2); at + 8 <= size;) {
    const unsigned char *p = xml + at;
    size_t n = le32(p + 4), h = le16(p + 2);
    if (n < h || h < 8 || n > size - at || (le16(p) == 1 && axml_pool(&pool, p, n))) break;
    if (le16(p) == 0x102 && n >= 36) {
      const char *tag = axml_string(&pool, le32(p + 20));
      size_t start = 16 + le16(p + 24), stride = le16(p + 26), count = le16(p + 28);
      if (!tag || start > n || stride < 20 || count > (n - start) / stride) break;
      if (luna_streq(tag, "adaptive-icon")) adaptive = true;
      const int layer = luna_streq(tag, "background") ? 0 : luna_streq(tag, "foreground") ? 1 : -1;
      for (size_t i = 0; adaptive && layer >= 0 && i < count; ++i) {
        const unsigned char *a = p + start + i * stride;
        const char *key = axml_string(&pool, le32(a + 4));
        if (key && luna_streq(key, "drawable") && a[15] == 1) layers[layer] = le32(a + 16);
      }
    }
    at += n;
  }
  axml_free(&pool);
  return adaptive;
}
/* Paints one drawable: a bitmap, a colour, or an adaptive icon of those. */
static bool icon_draw(struct package_resources *r, uint32_t id, unsigned char *icon, int size, bool nested)
{
  struct registered_value v;
  size_t owner = 0;
  const char *path = package_resource(r, id, &v, &owner);
  if (!path) return false;
  if (v.type >= 28 && v.type <= 31) {
    const unsigned char colour[4] = {(unsigned char)(v.data >> 16), (unsigned char)(v.data >> 8), (unsigned char)v.data, (unsigned char)(v.data >> 24)};
    icon_paint(icon, colour, 1, 1, size);
    return true;
  }
  size_t n = 0;
  unsigned char *data = *path ? zip_entry_memory(&r->zips[owner], zip_find(&r->zips[owner], path), &n, 16u << 20) : NULL;
  if (!data) return false;
  bool drawn = false;
  uint32_t layers[2];
  int w = 0, h = 0;
  if (suffix(path, ".xml")) {
    /* The visible part is the middle 72 of 108 units. */
    drawn = !nested && adaptive_icon_layers(data, n, layers) && layers[1] &&
            (!layers[0] || icon_draw(r, layers[0], icon, ICON_SIZE * 3 / 2, true)) &&
            icon_draw(r, layers[1], icon, ICON_SIZE * 3 / 2, true);
  } else {
    unsigned char *pixels = NULL;
    const bool webp = dvm_image_webp_decode(data, n, &w, &h, &pixels);
    if (!webp) pixels = luna_overlay_image_decode(data, n, &w, &h);
    if (pixels && w > 0 && h > 0) {
      icon_paint(icon, pixels, w, h, size);
      drawn = true;
    }
    if (webp) free(pixels);
    else if (pixels) luna_overlay_image_free(pixels);
  }
  free(data);
  return drawn;
}
/* Rounded corners, as a launcher masks an adaptive icon's square. */
static void icon_round(unsigned char *icon)
{
  const double radius = ICON_SIZE * .22;
  for (int y = 0; y < ICON_SIZE; ++y)
    for (int x = 0; x < ICON_SIZE; ++x) {
      const double px = x + .5 < ICON_SIZE / 2. ? x + .5 : ICON_SIZE - x - .5;
      const double py = y + .5 < ICON_SIZE / 2. ? y + .5 : ICON_SIZE - y - .5;
      if (px >= radius || py >= radius) continue;
      const double out = sqrt((radius - px) * (radius - px) + (radius - py) * (radius - py)) - radius + .5;
      unsigned char *a = icon + ((size_t)y * ICON_SIZE + x) * 4 + 3;
      if (out > 0) *a = out >= 1 ? 0 : (unsigned char)(*a * (1 - out));
    }
}

/* Writes what the launcher shows of a package into `dir`: ".icon.png", and
 * ".launcher" with the language, the label and the activity. */
static int package_display_write(const char *dir, const char *base, const char *const *apks, size_t count, const char *language)
{
  char target[APK_PATH], temp[APK_PATH], text[1024], shown[256];
  struct manifest *m = calloc(1, sizeof *m);
  struct package_resources r = {.zips = calloc(count, sizeof *r.zips), .tables = calloc(count, sizeof *r.tables)};
  unsigned char *icon = calloc(ICON_SIZE * ICON_SIZE, 4);
  int result = !m || !r.zips || !r.tables || !icon || path_join(target, sizeof target, dir, ".icon.png") || manifest_path(base, m) ? -1 : 0;
  for (size_t i = 0; !result && i < count; ++i) {
    if (zip_open(&r.zips[i], apks[i])) {
      result = -1;
      break;
    }
    r.tables[i] = (struct manifest_resources){.zip = &r.zips[i], .sdk = (unsigned)lunaria_sdk_int(), .language = language};
    r.count = i + 1;
  }
  if (!result) {
    struct registered_value v;
    size_t owner;
    const char *label = m->label_id ? package_resource(&r, m->label_id, &v, &owner) : m->label;
    snprintf(shown, sizeof shown, "%s", label && *label ? label : m->package);
    for (char *p = shown; *p; ++p) if ((unsigned char)*p < 32) *p = ' ';
    if (m->icon_id && icon_draw(&r, m->icon_id, icon, ICON_SIZE, false) &&
        snprintf(temp, sizeof temp, "%s.new", target) < (int)sizeof temp) {
      struct registered_value kind;
      const char *path = package_resource(&r, m->icon_id, &kind, &owner);
      if (path && suffix(path, ".xml")) icon_round(icon);
      if (!stbi_write_png(temp, ICON_SIZE, ICON_SIZE, 4, icon, ICON_SIZE * 4) || luna_file_rename(temp, target))
        luna_file_unlink(temp);
    }
    snprintf(text, sizeof text, "%s\n%s\n%s\n", language, shown, m->activity);
    result = text_file_write(dir, ".launcher", text);
  }
  for (size_t i = 0; i < r.count; ++i) {
    manifest_resources_free(&r.tables[i]);
    zip_close(&r.zips[i]);
  }
  free(r.zips);
  free(r.tables);
  free(icon);
  manifest_free(m);
  return result;
}
/* Worked out once per installed version and language. */
static int installed_display(const char *root, const char *package, luna_launcher_app *app)
{
  char dir[APK_PATH], language[5], cached[16], activity[512] = "";
  memset(app, 0, sizeof *app);
  if (installed_dir(root, package, dir, sizeof dir) || copy_text(app->package, sizeof app->package, package) ||
      path_join(app->icon, sizeof app->icon, dir, ".icon.png")) return -1;
  display_language(language);
  if (text_file_line(dir, ".launcher", 0, cached, sizeof cached) || strcmp(cached, language)) {
    struct package_set set;
    if (package_set_read(dir, &set)) return -1;
    const char **paths = calloc(set.count + 1, sizeof *paths);
    for (size_t i = 0; paths && i < set.count; ++i) paths[i] = set.apks[i].path;
    const int failed = !paths || set.base == set.count || package_display_write(dir, paths[set.base], paths, set.count, language);
    free(paths);
    package_set_free(&set);
    if (failed) return -1;
  }
  if (text_file_line(dir, ".launcher", 1, app->label, sizeof app->label)) return -1;
  (void)text_file_line(dir, ".launcher", 2, activity, sizeof activity);
  if (!exists(app->icon)) app->icon[0] = 0;
  return *activity ? 0 : 1;     /* 1: nothing a launcher could start */
}
static int installed_list(const char *root, luna_launcher_app **apps, size_t *count)
{
  char **names;
  size_t n, kept = 0;
  *apps = NULL;
  *count = 0;
  if (installed_names(root, &names, &n)) return -1;
  luna_launcher_app *list = n ? calloc(n, sizeof *list) : NULL;
  for (size_t i = 0; i < n; ++i) {
    char rel[512], data[APK_PATH];
    snprintf(rel, sizeof rel, "data/%s", names[i]);
    if (list && !installed_display(root, names[i], &list[kept])) {
      if (path_join(data, sizeof data, root, rel) || !luna_file_realpath(data, list[kept].data, sizeof list[kept].data)) list[kept].data[0] = 0;
      ++kept;
    }
    free(names[i]);
  }
  free(names);
  *apps = list;
  *count = kept;
  return n && !list ? -1 : 0;
}

/* ---- recently opened files ----
 * <root>/system/recent/<hash of the path>/: ".launcher" and ".icon.png" as for
 * an installed application, and ".recent" with these lines. */
enum { RECENT_FILE, RECENT_PROFILE, RECENT_PACKAGE, RECENT_CONTENT, RECENT_TIME };
enum { RECENT_SHOWN = 5, RECENT_KEPT = 12 };      /* a file on a drive that is not there now is kept, not shown */
struct recent_file {
  char dir[APK_PATH];
  unsigned long long time;
};
static int recent_dir(const char *root, const char *file, char *out, size_t cap)
{
  char rel[64];
  uint64_t hash = UINT64_C(14695981039346656037);
  for (const unsigned char *p = (const unsigned char *)file; *p; ++p) hash = (hash ^ *p) * UINT64_C(1099511628211);
  snprintf(rel, sizeof rel, "system/recent/%016llx", (unsigned long long)hash);
  return path_join(out, cap, root, rel);
}
static int recent_newer(const void *a, const void *b)
{
  const unsigned long long x = ((const struct recent_file *)a)->time, y = ((const struct recent_file *)b)->time;
  return (x < y) - (x > y);
}
/* Newest first. */
static size_t recent_read(const char *root, struct recent_file **files)
{
  char path[APK_PATH], line[32];
  size_t count = 0;
  *files = NULL;
  luna_directory *d = path_join(path, sizeof path, root, "system/recent") ? NULL : luna_directory_open(path);
  if (!d) return 0;
  for (luna_directory_entry *e; (e = luna_directory_read(d));) {
    struct recent_file f;
    if (*e->d_name == '.' || path_join(f.dir, sizeof f.dir, path, e->d_name) ||
        text_file_line(f.dir, ".recent", RECENT_TIME, line, sizeof line)) continue;
    f.time = strtoull(line, NULL, 10);
    struct recent_file *grown = realloc(*files, (count + 1) * sizeof *grown);
    if (!grown) break;
    *files = grown;
    grown[count++] = f;
  }
  luna_directory_close(d);
  if (count) qsort(*files, count, sizeof **files, recent_newer);
  return count;
}
static void recent_add(const char *root, const char *file, const char *package, const char *profile, uint64_t hash,
                       const char *base, const char *const *apks, size_t count)
{
  char dir[APK_PATH], content[24], old[24], language[5], cached[16], text[APK_PATH + 512];
  if (strpbrk(file, "\r\n") || recent_dir(root, file, dir, sizeof dir) || mkdirs(dir)) return;
  snprintf(content, sizeof content, "%016llx", (unsigned long long)hash);
  display_language(language);
  if (text_file_line(dir, ".recent", RECENT_CONTENT, old, sizeof old) || strcmp(old, content) ||
      text_file_line(dir, ".launcher", 0, cached, sizeof cached) || strcmp(cached, language)) {
    char icon[APK_PATH];
    if (!path_join(icon, sizeof icon, dir, ".icon.png")) luna_file_unlink(icon);
    if (package_display_write(dir, base, apks, count, language)) {
      const char *leaf = strrchr(file, '/');
      snprintf(text, sizeof text, "%s\n%.255s\n\n", language, leaf ? leaf + 1 : file);
      (void)text_file_write(dir, ".launcher", text);
    }
  }
  snprintf(text, sizeof text, "%s\n%s\n%s\n%s\n%llu\n", file, profile, package, content, (unsigned long long)time(NULL));
  (void)text_file_write(dir, ".recent", text);
  struct recent_file *files;
  const size_t n = recent_read(root, &files);
  for (size_t i = RECENT_KEPT; i < n; ++i) (void)remove_tree(files[i].dir);
  free(files);
}
/* Appends them to the installed applications, which show a package better than its file does. */
static void recent_list(const char *root, luna_launcher_app **apps, size_t *count)
{
  struct recent_file *files;
  const size_t n = recent_read(root, &files), installed = *count;
  for (size_t i = 0; i < n && *count < installed + RECENT_SHOWN; ++i) {
    luna_launcher_app *grown = realloc(*apps, (*count + 1) * sizeof *grown);
    if (!grown) break;
    *apps = grown;
    luna_launcher_app *app = &grown[*count];
    memset(app, 0, sizeof *app);
    if (text_file_line(files[i].dir, ".recent", RECENT_FILE, app->file, sizeof app->file) || !exists(app->file) ||
        text_file_line(files[i].dir, ".recent", RECENT_PACKAGE, app->package, sizeof app->package) ||
        text_file_line(files[i].dir, ".launcher", 1, app->label, sizeof app->label) ||
        path_join(app->icon, sizeof app->icon, files[i].dir, ".icon.png")) continue;
    bool known = false;
    for (size_t k = 0; k < installed && !known; ++k) known = !strcmp(grown[k].package, app->package);
    if (known) continue;
    if (!exists(app->icon)) app->icon[0] = 0;
    ++*count;
  }
  free(files);
}

/* ---- shortcuts ---- */

static void put32be(unsigned char *p, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) p[i] = (unsigned char)(v >> (24 - 8 * i));
}
/* Both icon containers take a 256x256 PNG as it is behind a small header. */
static int icon_container_write(const char *png, const char *target, bool icns)
{
  size_t n = 0;
  FILE *in = open_file(png, "rb");
  unsigned char *data = malloc(1u << 20);
  if (in && data) n = fread(data, 1, 1u << 20, in);
  if (in) fclose(in);
  unsigned char header[22] = {0};
  size_t h = 0;
  if (icns) {
    memcpy(header, "icns", 4);
    put32be(header + 4, (uint32_t)n + 16);
    memcpy(header + 8, "ic08", 4);
    put32be(header + 12, (uint32_t)n + 8);
    h = 16;
  } else {
    header[2] = header[4] = 1;      /* one icon; 0x0 means 256x256 */
    header[10] = 1;
    header[12] = 32;
    put32(header + 14, (uint32_t)n);
    put32(header + 18, sizeof header);
    h = sizeof header;
  }
  FILE *out = n && n < 1u << 20 ? open_file(target, "wb") : NULL;
  int result = out && fwrite(header, 1, h, out) == h && fwrite(data, 1, n, out) == n ? 0 : -1;
  if (out && fclose(out)) result = -1;
  free(data);
  return result;
}
static int package_shortcut(const char *root, const char *conf, const char *package)
{
  luna_launcher_app app;
  char exe[APK_PATH], dir[APK_PATH], icon[APK_PATH] = "", profile[65] = "default";
  const int shown = installed_display(root, package, &app);
  if (shown) return apk_error(shown < 0 ? "%s is not installed" : "%s has no launcher Activity", package);
  if (luna_os_executable_path(exe, sizeof exe) || installed_dir(root, package, dir, sizeof dir)) return -1;
  if (*app.icon) {
#if defined(_WIN32)
    if (path_join(icon, sizeof icon, dir, ".icon.ico") || icon_container_write(app.icon, icon, false)) icon[0] = 0;
#elif defined(__APPLE__)
    if (path_join(icon, sizeof icon, dir, ".icon.icns") || icon_container_write(app.icon, icon, true)) icon[0] = 0;
#else
    if (copy_text(icon, sizeof icon, app.icon)) return -1;
#endif
  }
  if (text_file_line(dir, ".last-profile", 0, profile, sizeof profile) || !profile_valid(profile)) strcpy(profile, "default");
  const char *const args[] = {"--config", conf, "--data-root", root, "--profile", profile, package, NULL};
  const struct luna_shortcut shortcut = {.package = package, .name = app.label, .executable = exe, .icon = icon, .args = args};
  if (luna_os_shortcut_create(&shortcut)) return apk_error("cannot create the shortcut: %s", strerror(errno));
  return 0;
}

/* `root` holds the package and its data. Where no common data root is set, the
 * package's own section of lunaria.conf may put the data elsewhere. */
static int package_uninstall(const char *root, bool root_set, const char *conf, const char *package, bool delete_data)
{
  char dir[APK_PATH], old[APK_PATH], rel[512], data_root[APK_PATH], path[APK_PATH], real[APK_PATH];
  if (installed_dir(root, package, dir, sizeof dir) || google_package_path(package) || !directory(dir))
    return apk_error("%s is not installed", package);
  if (package_running(root, package)) return apk_error("%s is running; close it first", package);
  installed_cache_remove(root, package);
  (void)luna_os_shortcut_remove(package);
  snprintf(rel, sizeof rel, "system/packages/.old-%s", package);
  if (path_join(old, sizeof old, root, rel) || remove_tree(old) || luna_file_rename(dir, old) || remove_tree(old))
    return apk_error("cannot remove %s: %s", dir, strerror(errno));
  fprintf(stderr, "[apk] uninstalled %s\n", package);
  if (!delete_data) return 0;
  conf_get(conf, package, "LUNARIA_DATA_ROOT", path, sizeof path);
  if (root_set || !*path ? copy_text(data_root, sizeof data_root, root) :
      absolute_path(path, data_root, sizeof data_root)) return -1;
  snprintf(rel, sizeof rel, "data/%s", package);
  if (path_join(path, sizeof path, data_root, rel)) return -1;
  /* The directory may be a link to another volume: empty the real one as well. */
  if (luna_file_realpath(path, real, sizeof real) && remove_tree(real))
    return apk_error("cannot delete %s: %s", real, strerror(errno));
  if (remove_tree(path)) return apk_error("cannot delete %s: %s", path, strerror(errno));
  snprintf(rel, sizeof rel, "profiles/%s", package);
  if (path_join(path, sizeof path, data_root, rel) || remove_tree(path))
    return apk_error("cannot delete %s: %s", path, strerror(errno));
  fprintf(stderr, "[apk] deleted the data of %s\n", package);
  return 0;
}

/* No application on the command line: ask which to open and how this
 * installation is set up, save what was changed, and carry on as if the path
 * had been given.  The data folder leads because it is the one choice that
 * cannot be taken back: a later run pointed elsewhere does not find what an
 * earlier one downloaded. */
static int launcher_ask(int *argc, const char ***argv)
{
  static const char *const devices[] = {"", "pixel6", "pixel6pro", "pixel7", "galaxys21", "lunaria", NULL};
  static const struct {
    const char *key, *label, *hint;
    int folder, compact;
  } fields[] = {
    {"LUNARIA_DATA_ROOT", "Data folder", "Where the app's files live. Keep it set: a different folder starts from nothing.", 1, 0},
    {"LUNARIA_CACHE_DIR", "Package cache folder", "Empty: cache/packages inside the data folder.", 1, 0},
    {"LUNARIA_DEVICE", "Device", "", 0, 1},
    {"LUNARIA_WIDTH", "Width (px)", "", 0, 1},
    {"LUNARIA_HEIGHT", "Height (px)", "", 0, 1},
  };
  enum { FIELDS = sizeof fields / sizeof fields[0] };
  static luna_launcher_setting settings[sizeof fields / sizeof fields[0]];
  static char chosen[APK_PATH], conf[APK_PATH], before[sizeof fields / sizeof fields[0]][1024];
  static char profile[65];
  static const char *synthesized[5];
  if (conf_default_path(conf, sizeof conf))
    return -1;
  for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++) {
    settings[i].key = fields[i].key;
    settings[i].label = fields[i].label;
    settings[i].hint = fields[i].hint;
    settings[i].folder = fields[i].folder;
    settings[i].compact = fields[i].compact;
    settings[i].choices = luna_streq(fields[i].key, "LUNARIA_DEVICE") ? devices : NULL;
    const char *env = getenv(fields[i].key);
    if (env && *env && strlen(env) < sizeof settings[i].value)
      strcpy(settings[i].value, env);
    else
      conf_get(conf, NULL, fields[i].key, settings[i].value, sizeof settings[i].value);
    strcpy(before[i], settings[i].value);
  }
  /* Installing, uninstalling and shortcuts come back to this screen. */
  char notice[APK_PATH + 512] = "";
  struct luna_launcher_home home = {.notice = notice};
  for (;;) {
    char root[APK_PATH], cwd[APK_PATH], package[256];
    luna_launcher_app *apps = NULL;
    const char *set_root = settings[0].value;
    if (!apk_getcwd(cwd, sizeof cwd) || absolute_path(*set_root ? set_root : cwd, root, sizeof root)) return -1;
    (void)installed_list(root, &apps, &home.count);
    recent_list(root, &apps, &home.count);
    home.apps = apps;
    const int picked = luna_launcher_home(chosen, sizeof chosen, settings, FIELDS, &home);
    free(apps);
    if (picked) return 1;
    notice[0] = last_error[0] = 0;
    home.failed = 0;
    /* The folders may just have been edited. */
    set_root = settings[0].value;
    if (absolute_path(*set_root ? set_root : cwd, root, sizeof root)) return -1;
    if (*settings[1].value ? env_set("LUNARIA_CACHE_DIR", settings[1].value, true) : luna_os_unsetenv("LUNARIA_CACHE_DIR")) return -1;
    if (home.action == LUNA_LAUNCHER_OPEN || home.action == LUNA_LAUNCHER_START || home.action == LUNA_LAUNCHER_START_PROFILE) {
      /* A recent file starts as it last did; its record knows the profile. */
      char dir[APK_PATH];
      if (home.action != LUNA_LAUNCHER_START || recent_dir(root, chosen, dir, sizeof dir) ||
          text_file_line(dir, ".recent", RECENT_PROFILE, profile, sizeof profile) || !profile_valid(profile)) profile[0] = 0;
      break;
    }
    if (home.action == LUNA_LAUNCHER_FORGET) {
      char dir[APK_PATH];
      if (!recent_dir(root, chosen, dir, sizeof dir)) (void)remove_tree(dir);
    } else if (home.action == LUNA_LAUNCHER_INSTALL) {
      luna_launcher_working("Installing", chosen);
      home.failed = package_install_file(root, chosen, package, sizeof package);
      if (!home.failed) snprintf(notice, sizeof notice, "Installed %s.", package);
      if (luna_launcher_cancelled()) return 1;
    } else if (home.action == LUNA_LAUNCHER_SHORTCUT) {
      home.failed = package_shortcut(root, conf, chosen);
      if (!home.failed) snprintf(notice, sizeof notice, "Created a shortcut to %s.", chosen);
    } else if (home.action == LUNA_LAUNCHER_UNINSTALL || home.action == LUNA_LAUNCHER_UNINSTALL_DATA) {
      luna_launcher_working("Uninstalling", chosen);
      home.failed = package_uninstall(root, *set_root != 0, conf, chosen, home.action == LUNA_LAUNCHER_UNINSTALL_DATA);
      if (!home.failed) snprintf(notice, sizeof notice, "Uninstalled %s.", chosen);
    }
    if (home.failed) snprintf(notice, sizeof notice, "%s", *last_error ? last_error : "That did not work. Start lunaria from a terminal to see the log.");
  }
  struct conf_change changes[sizeof fields / sizeof fields[0]];
  size_t count = 0;
  for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i)
    if (strcmp(before[i], settings[i].value))
      changes[count++] = (struct conf_change){fields[i].key, settings[i].value, SIZE_MAX};
  if (conf_save(conf, changes, count)) return -1;
  for (size_t i = 0; i < count; ++i) {
    const char *key = changes[i].key, *value = changes[i].value;
    if (*value && env_set(key, value, true)) return -1;
    if (!*value && luna_os_unsetenv(key))
      return apk_error("cannot clear %s: %s", key, strerror(errno));
  }
  if (env_set("LUNARIA_CONF", conf, true))
    return -1;
  synthesized[0] = *argc > 0 ? (*argv)[0] : "lunaria";
  int n = 1;
  if (home.action == LUNA_LAUNCHER_START_PROFILE) synthesized[n++] = "--choose-profile";
  if (*profile) {
    synthesized[n++] = "--profile";
    synthesized[n++] = profile;
  }
  synthesized[n++] = chosen;
  synthesized[n] = NULL;
  *argc = n;
  *argv = synthesized;
  return 0;
}

/* 0: enter the loader, 1: command completed, -1: failure. */
static void restart_remember(int argc, const char **argv);
static int restart_environment_remember(void);
static int restart_environment_option(const char *key, const char *value);
static int apk_prepare_inner(int *argc, const char ***argv)
{
  if (*argc >= 2 && (!strcmp((*argv)[1], "--apk-process-arm64") || !strcmp((*argv)[1], "--apk-process-arm32") ||
                     !strcmp((*argv)[1], "--service-process-arm64") || !strcmp((*argv)[1], "--service-process-arm32")))
    return 0;
  if (restart_environment_remember()) return apk_error("cannot retain the launch environment");
  if (*argc < 2) {
    /* Started with nothing to run (a double-clicked app, a launcher icon).
     * Without a display there is nobody to ask. */
    const int asked = launcher_ask(argc, argv);
    if (asked) {
      luna_launcher_end(0);
      if (asked > 0)
        apk_help();
      return asked > 0 ? 1 : -1;
    }
  }
  restart_remember(*argc, *argv);
  bool list = false, prepare = false, install = false, choose = false, profile_requested = false;
  bool system_install = false, google_setup = false;
  enum { STORE_NONE, STORE_INSTALL, STORE_UNINSTALL, STORE_LIST, STORE_SHORTCUT } store = STORE_NONE;
  bool delete_data = false, started_installed = false;
  /* --service-host: prepare this package exactly as for a launch, then run it as a
   * headless component host (control socket on fd 3) instead of its launcher. */
  bool service_host = false;
  bool launch_ui_ready = false;
  int at = 1;
  for (; at < *argc; at++) {
    const char *arg = (*argv)[at];
    if (luna_streq(arg, "--")) {
      at++;
      break;
    }
    if (*arg != '-')
      break;
    if (luna_streq(arg, "--help") || luna_streq(arg, "-h")) {
      apk_help();
      return 1;
    }
    if (luna_streq(arg, "--list-devices")) {
      for (const struct lunaria_device *const *dev = lunaria_device_list(); *dev; ++dev)
        printf("%-12s %s (Android API %d)\n", (*dev)->key, (*dev)->model, (*dev)->sdk);
      return 1;
    }
    if (luna_streq(arg, "--list-profiles")) {
      list = true;
      continue;
    }
    if (luna_streq(arg, "--prepare-profile")) {
      prepare = true;
      continue;
    }
    if (luna_streq(arg, "--service-host")) {
      service_host = true;
      continue;
    }
    if (luna_streq(arg, "--fullscreen")) {
      if (env_set("LUNARIA_FULLSCREEN", "1", true)) return -1;
      continue;
    }
    if (luna_streq(arg, "--install-only")) {
      install = true;
      continue;
    }
    if (luna_streq(arg, "--install") || luna_streq(arg, "--uninstall") ||
        luna_streq(arg, "--list-installed") || luna_streq(arg, "--create-shortcut")) {
      store = luna_streq(arg, "--install") ? STORE_INSTALL : luna_streq(arg, "--uninstall") ? STORE_UNINSTALL :
              luna_streq(arg, "--list-installed") ? STORE_LIST : STORE_SHORTCUT;
      continue;
    }
    if (luna_streq(arg, "--delete-data")) {
      delete_data = true;
      continue;
    }
    if (luna_streq(arg, "--install-system") || luna_streq(arg, "--google-services")) {
      install = system_install = true;
      google_setup = luna_streq(arg, "--google-services");
      continue;
    }
    if (luna_streq(arg, "--choose-profile")) {
      choose = true;
      profile_requested = false;
      continue;
    }
    const char *key = NULL, *value = NULL;
    static const struct {
      const char *option, *key;
    } options[] = {
      {"--config", "LUNARIA_CONF"}, {"--data-root", "LUNARIA_DATA_ROOT"}, {"--profile", "LUNARIA_PROFILE"},
      {"--device", "LUNARIA_DEVICE"},
    };
    for (size_t i = 0; i < sizeof options / sizeof options[0]; i++) {
      size_t n = strlen(options[i].option);
      if (!strcmp(arg, options[i].option)) {
        if (++at >= *argc)
          return apk_error("%s requires a value", arg);
        key = options[i].key;
        value = (*argv)[at];
        break;
      }
      if (!strncmp(arg, options[i].option, n) && arg[n] == '=') {
        key = options[i].key;
        value = arg + n + 1;
        break;
      }
    }
    if (!key || !value || !*value)
      return apk_error("unknown or incomplete option: %s", arg);
    if (luna_streq(key, "LUNARIA_DEVICE")) {
      const struct lunaria_device *device = apk_device_find(value);
      if (!device) return apk_error("unknown device '%s'; see --list-devices", value);
      value = device->key;
    }
    if (env_set(key, value, true))
      return -1;
    if ((luna_streq(key, "LUNARIA_CONF") || luna_streq(key, "LUNARIA_DATA_ROOT") ||
         luna_streq(key, "LUNARIA_DEVICE")) &&
        restart_environment_option(key, value)) return -1;
    if (luna_streq(key, "LUNARIA_PROFILE")) {
      choose = false;
      profile_requested = true;
    }
  }
  char selected[APK_PATH], installed_base[APK_PATH];
  const char *argument;
  if (store == STORE_LIST ? at != *argc : store && *argc - at != 1)
    return apk_error(store == STORE_LIST ? "--list-installed takes no argument" :
                     store == STORE_INSTALL ? "specify one package file" : "specify one installed package name");
  if (delete_data && store != STORE_UNINSTALL) return apk_error("--delete-data belongs to --uninstall");
  /* A name instead of a file: an installed application, which needs the data
   * folder to be found. */
  const char *name = store || at >= *argc ? "" : (*argv)[at];
  if (store || (strchr(name, '.') && package_valid(name) && !suffix(name, ".so") && !suffix(name, ".apk") &&
                !suffix(name, ".ipa") && !exists(name))) {
    char where[APK_PATH], store_root[APK_PATH], settings_file[APK_PATH], package[256];
    if (!apk_getcwd(where, sizeof where) || conf_default_path(settings_file, sizeof settings_file) ||
        env_set("LUNARIA_CONF", settings_file, true) || config_load(settings_file, NULL)) return -1;
    const char *common = getenv("LUNARIA_DATA_ROOT");
    const bool root_set = common && *common;
    if (absolute_path(root_set ? common : where, store_root, sizeof store_root) || mkdirs(store_root)) return -1;
    if (store == STORE_INSTALL) {
      if (package_install_file(store_root, (*argv)[at], package, sizeof package)) return -1;
      printf("package=%s\n", package);
      return 1;
    }
    if (store == STORE_UNINSTALL) return package_uninstall(store_root, root_set, settings_file, (*argv)[at], delete_data) ? -1 : 1;
    if (store == STORE_SHORTCUT) return package_shortcut(store_root, settings_file, (*argv)[at]) ? -1 : 1;
    if (store == STORE_LIST) {
      luna_launcher_app *apps;
      size_t count;
      if (installed_list(store_root, &apps, &count)) return -1;
      for (size_t i = 0; i < count; ++i) printf("%s\t%s\n", apps[i].package, apps[i].label);
      free(apps);
      return 1;
    }
    if (luna_apk_installed_base(store_root, name, installed_base, sizeof installed_base)) {
      launch_in_window = true;
      return apk_error("%s is not installed in %s; install it with lunaria --install FILE", name, store_root);
    }
    argument = installed_base;
    started_installed = true;
  } else
  if (at == *argc && google_setup) {
    char note[APK_PATH + 128];
    snprintf(note, sizeof note, "Shared data folder: %s",
             env_value("LUNARIA_DATA_ROOT", "."));
    if (luna_launcher_pick_named(selected, sizeof selected, "Install Google services", note)) return 1;
    argument = selected;
  } else {
    if (at >= *argc || *argc - at != 1) return apk_error("specify one APK or module");
    argument = (*argv)[at];
  }
  bool container = suffix(argument, ".xapk") || suffix(argument, ".apks") || suffix(argument, ".apkm");
  if (!container && !suffix(argument, ".apk") && !suffix(argument, ".aab") && !zip_signature(argument)) {
    if (at != 1)
      return apk_error("APK options require an APK archive");
    return 0;
  }
  launch_in_window = ((!list && !prepare && !install) || choose || google_setup) && !service_host;
  char input[APK_PATH], decrypted[APK_PATH] = "", cwd[APK_PATH], exedir[APK_PATH], conf[APK_PATH], root[APK_PATH], cache[APK_PATH], pkgdir[APK_PATH], inst[APK_PATH], base[APK_PATH], ready[APK_PATH];
  if (!luna_file_realpath(argument, input, sizeof input)) return apk_error("cannot open %s: %s", argument, strerror(errno));
  if (!apk_getcwd(cwd, sizeof cwd) || luna_os_executable_path(exedir, sizeof exedir))
    return apk_error("cannot resolve the executable path");
  /* APKPure's XAPK endpoint also serves ordinary APKs. The extension is a
   * download label, not the archive structure: inspect the central directory
   * before both launcher metadata and installation choose a parsing path. */
  const char *archive = input;
  bool decrypted_input = false;
  if (suffix(argument, ".apkm") && !zip_signature(input)) {
    if (apkm_decrypt(input, decrypted, sizeof decrypted)) return -1;
    archive = decrypted;
    decrypted_input = true;
  }
  /* Keep one index from format detection through extraction. For a container
   * the same slot is reused for its base APK after unpacking. */
  struct zip apk = {0};
  struct manifest *m = calloc(1, sizeof *m), *split = NULL;
  struct text split_list = {0};
  char **apks = NULL;
  size_t apk_count = 0;
  int result = -1;
  if (!m || zip_open(&apk, archive)) goto done;
  container = !apk.manifest && !apk.bundle_manifest;
  char *slash = strrchr(exedir, '/');
  if (!slash) goto done;
  *slash = 0;
#ifdef __APPLE__
  /* A .app uses its Resources directory as the distribution root. */
  char resources[APK_PATH];
  if (!path_join(resources, sizeof resources, exedir, "../Resources") && directory(resources) && luna_file_realpath(resources, exedir, sizeof exedir)) {}
#endif
  if (conf_default_path(conf, sizeof conf) || env_set("LUNARIA_CONF", conf, true) || config_load(conf, NULL))
    goto done;
  if (!container && (copy_text(base, sizeof base, archive) || manifest_zip(&apk, m)))
    goto done;
  if (((!list && !prepare && !install) || choose || google_setup) && !service_host) {
    if (launcher_display_metadata(&apk, archive, container, m, conf) || font_defaults(exedir)) goto done;
    launch_ui_ready = luna_launcher_begin(input) != 0;
  }
  if (absolute_path(env_value("LUNARIA_DATA_ROOT", cwd), root, sizeof root) || mkdirs(root))
    goto done;
  /* The folder the launcher shows; a package's own settings may move it below. */
  char home_root[APK_PATH];
  uint64_t hash;
  if (copy_text(home_root, sizeof home_root, root) || archive_cache_hash(input, &hash)) goto done;
  if (!container && installed_apks(root, m->package, base, &apks, &apk_count, &hash)) goto done;
  if (package_cache_dir(root, hash, cache, sizeof cache) || mkdirs(cache) || path_join(pkgdir, sizeof pkgdir, cache, "pkg") || path_join(inst, sizeof inst, cache, "inst") || path_join(ready, sizeof ready, cache, ".ready"))
    goto done;
  bool hit = exists(ready) && !env_true("LUNARIA_NO_CACHE");
  fprintf(stderr, "[apk] Preparing %s%s\n", input, hit ? " (cached)" : "");
  fflush(stderr);
  if (container) {
    /* Keep contained APKs and expansion archives intact. */
    if (zip_extract(&apk, pkgdir, !hit, NULL))
      goto done;
    size_t capacity = 0;
    for (size_t i = 0; i < apk.count; i++)
      if (suffix(apk.entries[i].name, ".apk")) {
        char path[APK_PATH];
        if (path_join(path, sizeof path, pkgdir, apk.entries[i].name))
          goto done;
        if (append_name(&apks, &apk_count, &capacity, path)) goto done;
      }
    zip_close(&apk);
    if (!apk_count) {
      apk_error("container has no APKs");
      goto done;
    }
    qsort(apks, apk_count, sizeof(*apks), compare_names);
    for (size_t i = 0; i < apk_count; i++) {
      if (zip_open(&apk, apks[i]) || manifest_zip(&apk, m)) goto done;
      if (!*m->split) {
        if (copy_text(base, sizeof base, apks[i])) goto done;
        break;
      }
      zip_close(&apk);
    }
    if (!apk.f) {
      apk_error("container has no base APK");
      goto done;
    }
  }
  if (apk.bundle_config) {
    for (size_t i = 0; i < apk.count; i++) {
      char *name = apk.entries[i].name, *mapped = NULL;
      if (!strncmp(name, "base/", 5)) {
        mapped = name + 5;
        if (!strncmp(mapped, "dex/", 4)) mapped += 4;
        else if (!strncmp(mapped, "root/", 5)) mapped += 5;
      } else {
        char *module = strchr(name, '/');
        if (module && !strncmp(module + 1, "assets/", 7)) mapped = module + 1;
      }
      if (mapped) apk.entries[i].name = mapped;
    }
  }
  if (config_load(conf, m->package) || keymap_resolve(exedir))
    goto done;
  if (!luna_google_profile_valid(luna_google_profile_current())) {
    apk_error("invalid Google services environment name");
    goto done;
  }
  /* Package configuration can relocate data independently of the APK cache. */
  if (absolute_path(env_value("LUNARIA_DATA_ROOT", cwd), root, sizeof root) || mkdirs(root) || env_set("LUNARIA_DATA_ROOT", root, true))
    goto done;
  char olddata[APK_PATH], newdata[APK_PATH];
  if (path_join(olddata, sizeof olddata, root, "local/data") || path_join(newdata, sizeof newdata, root, "data"))
    goto done;
  if (directory(olddata) && !exists(newdata) && luna_file_rename(olddata, newdata))
    goto done;
  if (pif_publish(root))
    fprintf(stderr, "[apk] cannot write %s/data/adb/pif.json: %s\n", root, strerror(errno));
  if (list) {
    result = profiles_list(root, m->package) ? -1 : 1;
    goto done;
  }
  if (system_install && !google_package_path(m->package)) {
    apk_error("select a Google Play services, Play Store, or Google Services Framework APK/XAPK");
    goto done;
  }
  /* An installed application starts at once, as it was last used. */
  char chosen[65], package_home[APK_PATH];
  const bool installed = !container && apk_count && !installed_dir(root, m->package, package_home, sizeof package_home) && directory(package_home);
  if (started_installed && !profile_requested && !getenv("LUNARIA_PROFILE") &&
      !text_file_line(package_home, ".last-profile", 0, chosen, sizeof chosen) && profile_valid(chosen) &&
      env_set("LUNARIA_PROFILE", chosen, true)) goto done;
  if (choose || (!profile_requested && !list && !prepare && !install &&
                 ((launch_ui_ready && !started_installed) || env_true("LUNARIA_PROFILE_PROMPT")))) {
    if (profiles_choose(root, m->package, chosen, sizeof chosen) ||
        env_set("LUNARIA_PROFILE", chosen, true)) goto done;
  }
  char profile[65];
  if (copy_text(profile, sizeof profile, env_value("LUNARIA_PROFILE", "default"))) goto done;
  if (google_package_path(m->package)) {
    const char *selected = getenv("LUNARIA_GMS_PROFILE");
    if (selected && *selected) {
      if (profile_requested && strcmp(profile, selected)) {
        apk_error("Google services environment and app profile must match");
        goto done;
      }
      if (copy_text(profile, sizeof profile, selected)) goto done;
    } else if (env_set("LUNARIA_GMS_PROFILE", profile, true)) goto done;
  } else if (!prepare && !install && !system_install && luna_google_services_enabled() &&
             google_environment_claim(root)) goto done;
  if (profile_storage(exedir, root, m->package, profile))
    goto done;
  if (prepare) {
    char private_dir[APK_PATH];
    if (copy_text(private_dir, sizeof private_dir, getenv("ANDROID_FILES_DIR")))
      goto done;
    char *last = strrchr(private_dir, '/');
    if (last)
      * last = 0;
    printf("profile=%s\nprivate=%s\nexternal=%s\nobb=%s\nguest_root=%s\n", profile, private_dir, getenv("ANDROID_EXTERNAL_FILES_DIR"), getenv("ANDROID_EXTERNAL_OBB_DIR"), getenv("LUNARIA_GUEST_ROOT"));
    result = 1;
    goto done;
  }
  if (!hit && exists(ready) && luna_file_unlinkat(LUNA_AT_FDCWD, ready, 0))
    goto done;
  struct apk_abis abis = {0};
  if (zip_extract(&apk, inst, !hit, &abis)) goto done;
  /* Only a v1 signer needs the base archive after extraction. Release
   * its index before opening split archives whenever possible. */
  const struct zip_entry *signature = NULL;
  for (size_t i = 0; i < apk.count; ++i) {
    const char *name = apk.entries[i].name;
    if (!strncasecmp(name, "META-INF/", 9) &&
        (suffix(name, ".RSA") || suffix(name, ".DSA") || suffix(name, ".EC"))) {
      signature = &apk.entries[i];
      break;
    }
  }
  if (!signature) zip_close(&apk);
  if (apk_count > 1) {
    split = calloc(1, sizeof *split);
    if (!split) goto done;
  }
  for (size_t i = 0; i < apk_count; i++)
    if (strcmp(apks[i], base)) {
      struct zip z = {0};
      if (zip_open(&z, apks[i]))
        goto done;
      int r = manifest_zip(&z, split);
      if (!r && strcmp(split->package, m->package))
        r = apk_error("split package differs from base");
      if (!r)
        r = zip_extract(&z, inst, false, &abis);
      zip_close(&z);
      if (r)
        goto done;
      if (text_add_row(&split_list, ";", "%s|%s", split->split, apks[i]))
        goto done;
    }
  const char *arch = env_value("LUNARIA_ARCH", abis.arm64 ? "arm64-v8a" : abis.arm32 ? "armeabi-v7a" : abis.armeabi ? "armeabi" : "arm64-v8a");
  if (strcmp(arch, "arm64-v8a") && strcmp(arch, "armeabi-v7a") && strcmp(arch, "armeabi")) {
    apk_error("unsupported architecture: %s", arch);
    goto done;
  }
  char relative[128], libdir[APK_PATH], staged_apk[APK_PATH];
  snprintf(relative, sizeof relative, "lib/%s", arch);
  if (path_join(libdir, sizeof libdir, inst, relative) || mkdirs(libdir) || path_join(staged_apk, sizeof staged_apk, inst, "base.apk") || materialize(base, staged_apk))
    goto done;
  /* Across filesystems the extraction cache contains a copy. Binder peers
   * need the installed code path, including when the cache is on tmpfs. */
  const char *code_file = !container && apk_count ? base : staged_apk;
  if (env_set("ANDROID_PACKAGE_NAME", m->package, true) || env_set("ANDROID_PACKAGE_CODE_PATH", inst, true) || env_set("ANDROID_APK_FILE", code_file, true) || env_set("ANDROID_NATIVE_LIB_DIR", libdir, true) || env_set("ANDROID_SPLIT_APKS", text_get(&split_list), true))
    goto done;
  /* A package launched from the system installer retains its platform
   * identity. A standalone APK with the same manifest name does not. */
  luna_os_unsetenv("ANDROID_SYSTEM_SOURCE_DIR");
  const char *system_path = google_package_path(m->package);
  if (system_path && google_package_installed_input(root, system_path, m->package, input)) {
    char uid[16];
    snprintf(uid, sizeof uid, "%d", lunaria_android_system_package_uid(m->package));
    if (env_set("ANDROID_SYSTEM_SOURCE_DIR", strchr(system_path, '/'), true) ||
        env_default("LUNARIA_GUEST_UID", uid)) goto done;
  }
  if (installed) {
    char uid[16];
    snprintf(uid, sizeof uid, "%u", lunaria_android_installed_uid(m->package));
    if (env_default("LUNARIA_GUEST_UID", uid)) goto done;
  }
  /* `am start -n`: the component named here is launched instead of the manifest's launcher. */
  const char *forced_activity = getenv("LUNARIA_LAUNCH_ACTIVITY");
  if (forced_activity && *forced_activity && class_name(m->activity, sizeof m->activity, m->package, forced_activity))
    goto done;
  if (!install && !service_host && luna_streq(m->package, "com.google.android.gms") &&
      forced_activity && luna_streq(forced_activity, "com.android.settings.accounts.AddAccountSettings") &&
      google_sign_in_enter(root, profile)) goto done;
  const char *component_process = service_host ? getenv("ANDROID_PROCESS_NAME") : NULL;
  const struct {
    const char *key, *value;
  } metadata[] = {
    {"ANDROID_LAUNCH_ACTIVITY", m->activity}, {"ANDROID_APPLICATION_CLASS", m->application},
    {"ANDROID_APPLICATION_PROCESS", m->application_process},
    { "ANDROID_PROCESS_NAME", component_process && *component_process ? component_process :
      service_host ? m->application_process : *m->activity_process ? m->activity_process : m->application_process
    },
    {"ANDROID_LAUNCH_CONFIG_CHANGES", m->config_changes},
    {"ANDROID_SCREEN_ORIENTATION", m->orientation}, {"ANDROID_THEME_RESOURCE", m->theme},
    {"ANDROID_RECEIVERS", text_get(&m->receivers)}, {"ANDROID_RECEIVER_FILTERS", text_get(&m->receiver_filters)}, {"ANDROID_SERVICES", text_get(&m->services)},
    {"ANDROID_ACTIVITIES", text_get(&m->activities)}, {"ANDROID_ACTIVITY_FILTERS", text_get(&m->activity_filters)},
    {"ANDROID_CONTENT_PROVIDERS", text_get(&m->providers)}, {"ANDROID_REQUESTED_PERMISSIONS", text_get(&m->permissions)},
    {"ANDROID_MIN_SDK", m->min_sdk}, {"ANDROID_TARGET_SDK", m->target_sdk},
    {"ANDROID_USES_CLEARTEXT_TRAFFIC", m->cleartext},
    {"ANDROID_ENABLE_ON_BACK_INVOKED_CALLBACK", m->back_invoked},
    {"ANDROID_NETWORK_SECURITY_CONFIG", m->network_security},
    {"ANDROID_QUERY_ACTIONS", text_get(&m->query_actions)}, {"ANDROID_QUERY_PACKAGES", text_get(&m->query_packages)},
    {"ANDROID_USES_LIBRARIES", text_get(&m->libraries)},
  };
  char meta_dir[APK_PATH];
  int meta_dir_n = snprintf(meta_dir, sizeof meta_dir, "%s%s.lunaria-meta",
                            inst, *inst && inst[strlen(inst) - 1] != '/' ? "/" : "");
  bool have_meta_dir = meta_dir_n > 0 && (size_t)meta_dir_n < sizeof meta_dir;
#ifdef _WIN32
  size_t env_budget = 0;
#endif
  luna_os_unsetenv("LUNARIA_META_DIR");
  for (size_t i = 0; i < sizeof metadata / sizeof metadata[0]; i++) {
    const char *key = metadata[i].key;
    const char *value = metadata[i].value;
    char meta_path[APK_PATH];
    int meta_path_n = have_meta_dir
                      ? snprintf(meta_path, sizeof meta_path, "%s/%s", meta_dir, key)
                      : -1;
    bool have_meta_path = meta_path_n > 0 && (size_t)meta_path_n < sizeof meta_path;
    if (*value) {
      size_t klen = strlen(key), vlen = strlen(value);
      size_t entry_len = klen + 1 + vlen;
      /* Windows _putenv_s rejects name=value strings >= 32,767 chars (and may
       * invoke the invalid-parameter handler). On POSIX, keep pure env vars
       * unless setenv itself fails. Spill large manifest tables (or entries
       * that would push total manifest env vars past 24 KiB) to
       * <inst>/.lunaria-meta/<key> and expose the directory via LUNARIA_META_DIR. */
      bool spill = false;
#ifdef _WIN32
      spill = (entry_len >= 16384 || entry_len > 24576 - env_budget);
#endif
      if (!spill && !env_set(key, value, true)) {
#ifdef _WIN32
        env_budget += entry_len;
#endif
        if (have_meta_path)
          (void)luna_file_unlinkat(LUNA_AT_FDCWD, meta_path, 0);
        continue;
      }
      if (vlen > 64u * 1024u * 1024u) {
        apk_error("metadata %s (%zu bytes) exceeds 64 MiB limit", key, vlen);
        goto done;
      }
      if (!have_meta_path || mkdirs(meta_dir)) {
        apk_error("cannot prepare metadata spill path for %s (%zu bytes)", key, vlen);
        goto done;
      }
      errno = 0;
      FILE *mf = open_file(meta_path, "wb");
      int merror = !mf;
      int saved_errno = merror ? errno : 0;
      if (mf) {
        if (fwrite(value, 1, vlen, mf) != vlen) {
          merror = 1;
          saved_errno = errno;
        }
        if (fclose(mf) && !merror) {
          merror = 1;
          saved_errno = errno;
        }
      }
      if (merror) {
        (void)luna_file_unlinkat(LUNA_AT_FDCWD, meta_path, 0);
        apk_error("cannot store metadata %s (%zu bytes): %s", key, vlen,
                  saved_errno ? strerror(saved_errno) : "write failed");
        goto done;
      }
      if (env_set("LUNARIA_META_DIR", meta_dir, true)) {
        apk_error("cannot set LUNARIA_META_DIR for %s: %s", key, strerror(errno));
        goto done;
      }
      if (luna_os_unsetenv(key)) {
        apk_error("cannot clear environment variable %s after spilling metadata: %s",
                  key, strerror(errno));
        goto done;
      }
      fprintf(stderr, "[apk] metadata %s (%zu bytes) spilled to %s\n", key, vlen, meta_path);
    } else {
      luna_os_unsetenv(key);
      if (have_meta_path)
        (void)luna_file_unlinkat(LUNA_AT_FDCWD, meta_path, 0);
    }
  }
  /* A component host has no launcher Activity. Its process was chosen by AMS. */
  if (service_host ? env_set("ANDROID_SERVICE_HOST", "1", true) : (luna_os_unsetenv("ANDROID_SERVICE_HOST"), 0))
    goto done;
  luna_os_unsetenv("ANDROID_APK_SIGNER_PKCS7");
  if (signature) {
    char signer[APK_PATH];
    if (path_join(signer, sizeof signer, inst, ".lunaria-apk-signer.p7b") ||
        zip_write_path(&apk, signature, signer, NULL) ||
        env_set("ANDROID_APK_SIGNER_PKCS7", signer, true)) goto done;
    zip_close(&apk);
  }
  luna_launcher_progress("Preparing runtime files and OBB resources", NULL, 0, 0);
  fprintf(stderr, "[apk] Preparing runtime files and OBB resources\n");
  fflush(stderr);
  if (managed_setup(inst) || obb_setup(input, container ? pkgdir : NULL, inst, m->package) || font_defaults(exedir))
    goto done;
  if (env_default("LUNARIA_DEX_START", "1") || env_default("LUNARIA_JIT_UI", "1") || env_default("LUNARIA_A64_SELF_SCHED", "1"))
    goto done;
  /* Keep automatic activation for Cross Worlds. The power-save screen
   * accumulates notices without it, and the setting is independent of
   * LUNARIA_CODE_HOOKS. For gameplay checks and all performance runs,
   * including baselines, leave LUNARIA_SLEEP_DROP_NOTICES unset and verify
   * the launcher reports 1 and the runtime installs both notice hooks. */
  if (luna_streq(m->package, "com.netmarble.enn")) {
    if (env_default("LUNARIA_SLEEP_DROP_NOTICES", "1"))
      goto done;
    fprintf(stderr, "[apk] LUNARIA_SLEEP_DROP_NOTICES=%s\n",
            env_value("LUNARIA_SLEEP_DROP_NOTICES", "0"));
    /* The post-title load runs ~3.5x fewer guest instructions with the host
     * implementations of AES/DES/SHA1/CityHash/Stricmp/string conversion and
     * the Nk table scans (84 Gi -> 23 Gi).  Each returns what the guest
     * function returns; LUNARIA_CODE_HOOKS=0 runs the guest's own code. */
    if (env_default("LUNARIA_CODE_HOOKS", "1"))
      goto done;
    fprintf(stderr, "[apk] LUNARIA_CODE_HOOKS=%s\n",
            env_value("LUNARIA_CODE_HOOKS", "0"));
  }
  /* An Android process starts at the launcher Activity in the dex; the app
   * loads its own engine library from there. */
  static const char *main_module;
  main_module = service_host ? (luna_streq(arch, "arm64-v8a") ? "--service-process-arm64" : "--service-process-arm32")
                : (luna_streq(arch, "arm64-v8a") ? "--apk-process-arm64" : "--apk-process-arm32");
  static const char *newargs[4];
  FILE *stamp = open_file(ready, "wb");
  if (!stamp)
    goto done;
  int stamp_error = fputs("native-v1\n", stamp) < 0;
  if (fclose(stamp))
    stamp_error = 1;
  if (stamp_error) {
    luna_file_unlinkat(LUNA_AT_FDCWD, ready, 0);
    goto done;
  }
  fprintf(stderr, "[apk] %s: %s, %s, profile=%s\n[apk] installed view: %s\n", m->package, arch, hit ? "cache hit" : "installed", profile, inst);
  if (system_install && google_package_install(root, m->package, archive, base, container)) goto done;
  if (install) {
    printf("package=%s\nactivity=%s\narch=%s\ninstalled=%s\nmodule=%s\nconfigChanges=%s\n", m->package, m->activity, arch, inst, main_module, *m->config_changes ? m->config_changes : "0");
    result = 1;
    goto done;
  }
  /* A component host (e.g. Play services) has no launcher Activity by design. */
  if (!service_host && !*m->activity && env_true("LUNARIA_DEX_START")) {
    apk_error("manifest has no launcher Activity");
    goto done;
  }
  if (!service_host) {
    if (installed) (void)text_file_write(package_home, ".last-profile", profile);
    else if (!google_package_path(m->package)) {
      const char *only[] = {base};
      recent_add(home_root, input, m->package, profile, hash, base, apk_count ? (const char *const *)apks : only, apk_count ? apk_count : 1);
    }
    /* Held until this process ends. Somebody else holding it is no error: a
     * package file could always be started twice. */
    if (package_lock < 0) package_lock = running_lock(root, m->package, profile);
  }
  newargs[0] = (*argv)[0];
  newargs[1] = main_module;
  newargs[2] = service_host ? "3" : NULL;
  newargs[3] = NULL;
  *argv = newargs;
  *argc = service_host ? 3 : 2;
  result = 0;
done:
  zip_close(&apk);
  if (decrypted_input)
    luna_file_unlinkat(LUNA_AT_FDCWD, decrypted, 0);
  for (size_t i = 0; i < apk_count; i++)
    free(apks[i]);
  free(apks);
  text_free(&split_list);
  manifest_free(m);
  manifest_free(split);
  return result;
}


/* Restart and profile switching for the running app (the right-click menu).
 * A restart is the original command line again with --profile replaced: the
 * launcher's own choices (the APK it asked for) are part of that line. */
static char **g_restart_argv;
static int g_restart_argc;
static char **g_restart_environment;

static int restart_environment_remember(void)
{
  if (g_restart_environment) return 0;
#ifdef _WIN32
  char **source = _environ;
#else
  char **source = environ;
#endif
  size_t n = 0;
  while (source && source[n]) ++n;
  char **saved = calloc(n + 1, sizeof *saved);
  if (!saved) return -1;
  for (size_t i = 0; i < n; ++i) {
    saved[i] = strdup(source[i]);
    if (!saved[i]) {
      for (size_t k = 0; k < i; ++k) free(saved[k]);
      free(saved);
      return -1;
    }
  }
  g_restart_environment = saved;
  return 0;
}

/* Retain explicit common CLI options when returning to the launcher too.
 * Values derived from an APK's configuration are deliberately not retained. */
static int restart_environment_option(const char *key, const char *value)
{
  if (!g_restart_environment) return -1;
  size_t n = 0, key_length = strlen(key);
  while (g_restart_environment[n]) {
    if (!strncmp(g_restart_environment[n], key, key_length) && g_restart_environment[n][key_length] == '=') break;
    ++n;
  }
  char *entry = malloc(key_length + strlen(value) + 2);
  if (!entry) return -1;
  sprintf(entry, "%s=%s", key, value);
  if (!g_restart_environment[n]) {
    char **grown = realloc(g_restart_environment, (n + 2) * sizeof *grown);
    if (!grown) {
      free(entry);
      return -1;
    }
    g_restart_environment = grown;
    g_restart_environment[n + 1] = NULL;
  } else free(g_restart_environment[n]);
  g_restart_environment[n] = entry;
  return 0;
}

static void restart_remember(int argc, const char **argv)
{
  if (g_restart_argv) return;
  g_restart_argv = calloc((size_t)argc + 1, sizeof *g_restart_argv);
  if (!g_restart_argv) return;
  for (int i = 0; i < argc; ++i) {
    g_restart_argv[i] = strdup(argv[i]);
    if (!g_restart_argv[i]) {
      g_restart_argv = NULL;
      return;
    }
  }
  g_restart_argc = argc;
}

/* The content authorities an APK's manifest declares, separated by ';', as a
 * malloc'd string (empty when none).  The device uses it to know which package
 * owns a provider without starting that package.  -1 when the APK has no
 * readable manifest. */
int luna_apk_content_authorities(const char *apk_path, char **out)
{
  struct manifest *m = calloc(1, sizeof *m);
  struct text found = {0};
  int result = -1;
  *out = NULL;
  if (!m || manifest_path(apk_path, m)) goto done;
  /* Records are "name|authorities|metadata|process|..." after a "!2\n" header. */
  const char *record = text_get(&m->providers);
  if (!strncmp(record, "!2\n", 3)) record += 3;
  while (*record) {
    const char *end = strchr(record, '\n');
    const size_t length = end ? (size_t)(end - record) : strlen(record);
    const char *bar = memchr(record, '|', length);
    if (bar) {
      const char *authorities = bar + 1;
      const char *stop = memchr(authorities, '|', (size_t)(record + length - authorities));
      char *copy = luna_strndup(authorities, stop ? (size_t)(stop - authorities) : (size_t)(record + length - authorities));
      if (!copy || (*copy && text_append(&found, copy, ";"))) {
        free(copy);
        goto done;
      }
      free(copy);
    }
    record += length + (end ? 1 : 0);
  }
  *out = found.s ? found.s : strdup("");
  found.s = NULL;
  result = *out ? 0 : -1;
done:
  text_free(&found);
  manifest_free(m);
  return result;
}

const char *luna_apk_profile_current(void)
{
  const char *p = getenv("LUNARIA_PROFILE");
  return p && *p ? p : "default";
}

int luna_apk_profile_list(char (*names)[65], int max)
{
  const char *package = getenv("ANDROID_PACKAGE_NAME");
  const char *root = getenv("LUNARIA_DATA_ROOT");
  int n = 0;
  if (max < 1) return 0;
  snprintf(names[n++], 65, "default");
  if (!package || !*package || !root || !*root) return n;
  char dir[APK_PATH], relative[512];
  snprintf(relative, sizeof relative, "profiles/%s", package);
  if (path_join(dir, sizeof dir, root, relative)) return n;
  luna_directory *d = luna_directory_open(dir);
  if (!d) return n;
  luna_directory_entry *e;
  while (n < max && (e = luna_directory_read(d))) {
    char path[APK_PATH];
    if (!profile_valid(e->d_name) || luna_streq(e->d_name, "default")) continue;
    if (path_join(path, sizeof path, dir, e->d_name) || !directory(path)) continue;
    snprintf(names[n++], 65, "%.64s", e->d_name);
  }
  luna_directory_close(d);
  return n;
}

/* The next unused "profile-N". */
int luna_apk_profile_new_name(char *out, size_t cap)
{
  char names[64][65];
  const int n = luna_apk_profile_list(names, 64);
  for (int k = 2; k < 1000; ++k) {
    char want[65];
    bool taken = false;
    snprintf(want, sizeof want, "profile-%d", k);
    for (int i = 0; i < n; ++i) if (!strcmp(names[i], want)) taken = true;
    if (!taken) return copy_text(out, cap, want);
  }
  return -1;
}

static int apk_restart(const char *profile, const struct lunaria_device *device)
{
  char exe[APK_PATH];
  if (g_restart_argc < 2 || !g_restart_argv || !g_restart_environment ||
      luna_os_executable_path(exe, sizeof exe)) return -1;
  if (!profile) profile = luna_apk_profile_current();
  if (!profile_valid(profile)) return -1;
  const char **args = calloc((size_t)g_restart_argc + 5, sizeof *args);
  if (!args) return -1;
  int n = 0;
  bool separator = false;
  args[n++] = exe;
  for (int i = 1; i < g_restart_argc - 1; ++i) {
    const char *a = g_restart_argv[i];
    if (luna_streq(a, "--")) {
      separator = true;
      break;
    }
    if (luna_streq(a, "--profile") || (device && luna_streq(a, "--device"))) {
      ++i;
      continue;
    }
    if (!strncmp(a, "--profile=", 10) || luna_streq(a, "--choose-profile")) continue;
    if (device && !strncmp(a, "--device=", 9)) continue;
    args[n++] = a;
  }
  if (device) {
    args[n++] = "--device";
    args[n++] = device->key;
  }
  args[n++] = "--profile";
  args[n++] = profile;
  if (separator) args[n++] = "--";
  args[n++] = g_restart_argv[g_restart_argc - 1];
  args[n] = NULL;
  if (device) fprintf(stderr, "[apk] restarting under profile %s with device %s\n", profile, device->key);
  else fprintf(stderr, "[apk] restarting under profile %s\n", profile);
  fflush(NULL);
#ifdef _WIN32
  _execve(exe, args, (const char *const *)g_restart_environment);
#else
  execve(exe, (char *const *)args, g_restart_environment);
#endif
  free(args);
  return -1;
}

int luna_apk_restart(const char *profile)
{
  return apk_restart(profile, NULL);
}

int luna_apk_restart_device(const char *name)
{
  const struct lunaria_device *device = apk_device_find(name);
  return device ? apk_restart(NULL, device) : -1;
}

/* Launch a setup/account window without replacing the running application or
 * leaking its Android paths, profile, Binder sockets, or activity overrides. */
struct google_window_job {
  char executable[APK_PATH], root[APK_PATH], conf[APK_PATH], archive[APK_PATH];
  char profile[65];
  char **environment;
  enum { WINDOW_ACCOUNT, WINDOW_SETUP, WINDOW_APPLICATION } kind;
};
static void google_environment_free(char **env)
{
  if (!env) return;
  for (size_t i = 0; env[i]; ++i) free(env[i]);
  free(env);
}
static char **google_environment(int kind, const char *profile)
{
#ifdef _WIN32
  char **source = _environ;
#else
  char **source = environ;
#endif
  size_t count = 0;
  while (source && source[count]) ++count;
  char **env = calloc(count + 3, sizeof *env);
  if (!env) return NULL;
  size_t n = 0;
  for (size_t i = 0; i < count; ++i) {
    const char *s = source[i];
    if (!strncmp(s, "ANDROID_", 8)) continue;
    if (!strncmp(s, "LUNARIA_", 8) && strncmp(s, "LUNARIA_CACHE_DIR=", 18) &&
        strncmp(s, "LUNARIA_NET=", 12) && strncmp(s, "LUNARIA_PBUFFER=", 16)) continue;
    env[n] = strdup(s);
    if (!env[n++]) {
      google_environment_free(env);
      return NULL;
    }
  }
  if (kind == WINDOW_ACCOUNT) {
    env[n] = strdup("LUNARIA_LAUNCH_ACTIVITY=com.android.settings.accounts.AddAccountSettings");
    if (!env[n]) {
      google_environment_free(env);
      return NULL;
    }
    ++n;
    char selected[96];
    snprintf(selected, sizeof selected, "LUNARIA_GMS_PROFILE=%s", profile);
    env[n] = strdup(selected);
    if (!env[n]) {
      google_environment_free(env);
      return NULL;
    }
  }
  return env;
}
static void *google_window_run(void *opaque)
{
  struct google_window_job *job = opaque;
  char *setup_args[] = {job->executable, "--google-services", "--data-root", job->root,
                        "--config", job->conf, NULL
                       };
  char *account_args[] = {job->executable, "--data-root", job->root, "--config", job->conf,
                          "--profile", job->profile, job->archive, NULL
                         };
  char **args = job->kind == WINDOW_SETUP ? setup_args : account_args;
  int result = 0;
#ifdef _WIN32
  if (_spawnve(_P_WAIT, job->executable, (const char *const *)args,
               (const char *const *)job->environment) < 0) result = errno;
#else
  posix_spawn_file_actions_t actions;
  posix_spawnattr_t attributes;
  result = posix_spawn_file_actions_init(&actions);
  bool have_actions = !result, have_attributes = false;
  if (!result) {
    result = posix_spawnattr_init(&attributes);
    have_attributes = !result;
  }
#if defined(__APPLE__) && defined(POSIX_SPAWN_CLOEXEC_DEFAULT)
  if (!result) result = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT |
                                                  (job->kind == WINDOW_APPLICATION ? POSIX_SPAWN_SETPGROUP : 0));
#elif defined(__GLIBC__)
#if __GLIBC_PREREQ(2,34)
  if (!result) result = posix_spawn_file_actions_addclosefrom_np(&actions, 3);
  /* An application of its own outlives the one that opened it. */
  if (!result && job->kind == WINDOW_APPLICATION) result = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
#else
  if (!result) result = ENOTSUP;
#endif
#else
  if (!result) result = ENOTSUP;
#endif
  pid_t child;
  if (!result) result = posix_spawn(&child, job->executable, &actions, &attributes, args, job->environment);
  if (have_attributes) posix_spawnattr_destroy(&attributes);
  if (have_actions) posix_spawn_file_actions_destroy(&actions);
  if (!result) {
    int status;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
  }
#endif
  if (result) fprintf(stderr, "[apk] cannot open window: %s\n", strerror(result));
  const bool application = job->kind == WINDOW_APPLICATION;
  google_environment_free(job->environment);
  free(job);
  if (!application) atomic_store(&google_window_open, false);
  return NULL;
}
static int google_window_start(struct google_window_job *job)
{
  pthread_attr_t attributes;
  int rc = pthread_attr_init(&attributes);
  bool initialized = !rc;
  if (!rc) rc = pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
  pthread_t thread;
  if (!rc) rc = pthread_create(&thread, &attributes, google_window_run, job);
  if (initialized) pthread_attr_destroy(&attributes);
  return rc;
}
/* Starts an installed application in a process and window of its own, as the
 * Play Store's "Open" does. 1: started, 0: not an installed application (or
 * this one itself), -1: it could not be started. */
int luna_apk_open_installed(const char *package)
{
  const char *root = getenv("LUNARIA_DATA_ROOT"), *self = getenv("ANDROID_PACKAGE_NAME");
  char base[APK_PATH], dir[APK_PATH];
  if (!package || (self && !strcmp(self, package)) || google_package_path(package) ||
      luna_apk_installed_base(root, package, base, sizeof base) || installed_dir(root, package, dir, sizeof dir)) return 0;
  struct google_window_job *job = calloc(1, sizeof *job);
  if (!job) return -1;
  if (text_file_line(dir, ".last-profile", 0, job->profile, sizeof job->profile) || !profile_valid(job->profile))
    strcpy(job->profile, "default");
  int held = running_lock(root, package, job->profile);
  if (held < 0 && errno == EBUSY) {
    fprintf(stderr, "[apk] %s is already open\n", package);
    free(job);
    return 1;
  }
  if (held >= 0) luna_fd_close(held);
  job->kind = WINDOW_APPLICATION;
  int rc = -1;
  if (!copy_text(job->root, sizeof job->root, root) && !copy_text(job->archive, sizeof job->archive, package) &&
      !luna_os_executable_path(job->executable, sizeof job->executable) && !conf_default_path(job->conf, sizeof job->conf) &&
      (job->environment = google_environment(WINDOW_APPLICATION, NULL))) rc = google_window_start(job);
  if (!rc) return 1;
  google_environment_free(job->environment);
  free(job);
  if (rc > 0) errno = rc;
  return -1;
}
int luna_apk_google_package_installed(const char *package)
{
  char path[APK_PATH];
  luna_file_info info;
  return package && google_package_path(package) && !luna_apk_system_archive(package, path, sizeof path) &&
         !luna_file_infoat(LUNA_AT_FDCWD, path, &info, 0) && info.size > 22;
}
int luna_apk_google_services_installed(void)
{
  return luna_apk_google_package_installed("com.google.android.gms");
}
int luna_apk_google_services_busy(void)
{
  return atomic_load(&google_window_open);
}
int luna_apk_google_services_open(int setup, const char *profile)
{
  bool expected = false;
  if (!atomic_compare_exchange_strong(&google_window_open, &expected, true)) {
    errno = EBUSY;
    return -1;
  }
  struct google_window_job *job = calloc(1, sizeof *job);
  const char *root = getenv("LUNARIA_DATA_ROOT");
  if (!profile) profile = luna_google_profile_current();
  if (!job || !root || !*root || !luna_google_profile_valid(profile) ||
      copy_text(job->profile, sizeof job->profile, profile) || copy_text(job->root, sizeof job->root, root) ||
      luna_os_executable_path(job->executable, sizeof job->executable) ||
      conf_default_path(job->conf, sizeof job->conf) ||
      (!setup && luna_apk_system_archive("com.google.android.gms", job->archive, sizeof job->archive)) ||
      !(job->environment = google_environment(setup ? WINDOW_SETUP : WINDOW_ACCOUNT, profile))) {
    if (job) {
      google_environment_free(job->environment);
      free(job);
    }
    atomic_store(&google_window_open, false);
    return -1;
  }
  job->kind = setup ? WINDOW_SETUP : WINDOW_ACCOUNT;
  const int rc = google_window_start(job);
  if (rc) {
    google_environment_free(job->environment);
    free(job);
    atomic_store(&google_window_open, false);
    errno = rc;
    return -1;
  }
  return 0;
}

/* Starts over with no arguments: the screen a launch without an APK shows,
 * where another one can be chosen.  Returns only when it could not. */
int luna_apk_restart_launcher(void)
{
  char exe[APK_PATH];
  if (!g_restart_environment || luna_os_executable_path(exe, sizeof exe)) return -1;
  const char *args[2] = { exe, NULL };
  fprintf(stderr, "[apk] returning to the launcher\n");
  fflush(NULL);
#ifdef _WIN32
  _execve(exe, args, (const char *const *)g_restart_environment);
#else
  execve(exe, (char *const *)args, g_restart_environment);
#endif
  return -1;
}

int luna_apk_prepare(int *argc, const char ***argv)
{
  int result = apk_prepare_inner(argc, argv);
  if (result == 0 && host_driver_defaults()) result = apk_error("cannot configure host driver");
  if (luna_launcher_cancelled()) {
    if (result == 0) result = apk_error("installation cancelled");
    launch_in_window = false; /* whoever closed the window knows why */
  }
  if (!launch_in_window) corrupt_member[0] = 0; /* a command-line task reports on stderr only */
  luna_launcher_end(result == 0);
  return result;
}

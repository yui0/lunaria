/* libplist 2.3+ API on top of older libplist (Ubuntu 22.04 ships 2.2.0).
 *
 * The iOS host code is written against libplist 2.3+: PLIST_INT, plist_new_int,
 * plist_get_int_val, plist_mem_free, plist_err_t returns and
 * plist_read_from_file / four-argument plist_from_memory.  libplist 2.2.0 has
 * none of these (integers are PLIST_UINT, and the parsers and writers return
 * void), so when the Makefile probe finds an old library it defines
 * LUNARIA_LEGACY_PLIST and this header maps the new calls onto the old ones.
 * With a current libplist it only includes <plist/plist.h>. */
#ifndef LUNARIA_PLIST_COMPAT_H
#define LUNARIA_PLIST_COMPAT_H

#include <plist/plist.h>

#ifdef LUNARIA_LEGACY_PLIST

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define PLIST_INT PLIST_UINT
#define PLIST_ERR_SUCCESS 0

/* Old libplist stores every integer as 64 bits, signed or not. */
#define plist_new_int(v) plist_new_uint((uint64_t)(v))
#define plist_get_int_val(node, out) plist_get_uint_val((node), (uint64_t *)(out))

/* Buffers from plist_to_bin / plist_to_xml / plist_dict_next_item are malloc'd. */
#define plist_mem_free(p) free(p)

static inline int luna_plist_from_memory(const char *data, uint32_t length,
                                         plist_t *out, void *format)
{
  (void)format;
  *out = NULL;
  plist_from_memory(data, length, out);
  return *out ? 0 : -1;
}

static inline int luna_plist_from_bin(const char *data, uint32_t length, plist_t *out)
{
  *out = NULL;
  plist_from_bin(data, length, out);
  return *out ? 0 : -1;
}

static inline int luna_plist_to_bin(plist_t node, char **data, uint32_t *length)
{
  *data = NULL;
  *length = 0;
  plist_to_bin(node, data, length);
  return *data ? 0 : -1;
}

static inline int luna_plist_read_from_file(const char *path, plist_t *out, void *format)
{
  *out = NULL;
  FILE *file = fopen(path, "rb");
  if (!file) return -1;
  char *data = NULL;
  size_t size = 0, capacity = 0;
  for (;;) {
    if (size == capacity) {
      capacity = capacity ? capacity * 2 : 4096;
      char *grown = (char *)realloc(data, capacity);
      if (!grown) { free(data); fclose(file); return -1; }
      data = grown;
    }
    size_t n = fread(data + size, 1, capacity - size, file);
    if (n == 0) break;
    size += n;
  }
  fclose(file);
  int rc = size && size <= UINT32_MAX ? luna_plist_from_memory(data, (uint32_t)size, out, format) : -1;
  free(data);
  return rc;
}

#define plist_from_memory(data, length, out, format) luna_plist_from_memory((data), (length), (out), (format))
#define plist_from_bin(data, length, out) luna_plist_from_bin((data), (length), (out))
#define plist_to_bin(node, data, length) luna_plist_to_bin((node), (data), (length))
#define plist_read_from_file(path, out, format) luna_plist_read_from_file((path), (out), (format))

#endif /* LUNARIA_LEGACY_PLIST */

#endif

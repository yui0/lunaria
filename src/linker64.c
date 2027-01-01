/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/* Android-linker symbol scope for ELF32 and ELF64 guest images.  See linker64.h for
 * why the flat "one name -> one address" map this replaces is not equivalent.
 *
 * Everything here is read out of the *mapped* image through the dynamic
 * segment, exactly as the linker does: DT_SYMTAB / DT_STRTAB / DT_HASH /
 * DT_GNU_HASH / DT_VERSYM / DT_VERDEF / DT_VERNEED.  Section headers are not
 * consulted at all -- a stripped library has none, and a library that has them
 * is not obliged to agree with its own dynamic segment.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "linker64.h"

#include <elf.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "luna_vm.h"

#ifndef DT_GNU_HASH
#define DT_GNU_HASH 0x6ffffef5
#endif

#define LN64_VERSYM_HIDDEN 0x8000u
#define LN64_VER_LOCAL     0u
#define LN64_VER_GLOBAL    1u

/* Per-VM state of this module (see luna_vm.h). */
struct linker64_vm_state {
  _Atomic uint32_t image_end;
  ln64_ptr_fn g_ptr;
  void *g_ptr_user;
  struct ln64_module **mods;
  size_t mods_n;
  size_t mods_cap;
  struct ln64_module *globals;
  struct ln64_module *scope_root;
};
static void linker64_vm_init(void *p)
{
  struct linker64_vm_state *s = p;
  (void)s;
}
static inline struct linker64_vm_state *linker64_vm(void)
{
  return luna_vm_module(LUNA_VM_LINKER64, sizeof(struct linker64_vm_state), linker64_vm_init);
}
#define image_end (linker64_vm()->image_end)
#define g_ptr (linker64_vm()->g_ptr)
#define g_ptr_user (linker64_vm()->g_ptr_user)

uint32_t ln64_reserve_image(uint64_t requested, uint32_t span,
                            uint32_t floor, uint32_t limit)
{
  uint32_t end = atomic_load_explicit(&image_end, memory_order_relaxed);
  for (;;) {
    const uint32_t next = end < floor ? floor : end;
    const uint64_t base = requested ? requested : next;
    if (!span || base < next || base > limit || span > limit - base)
      return 0;
    const uint64_t reserved_end = (base + span + 0xffffu) & ~UINT64_C(0xffff);
    if (reserved_end > limit) return 0;
    if (atomic_compare_exchange_weak_explicit(&image_end, &end, (uint32_t)reserved_end,
                                              memory_order_relaxed, memory_order_relaxed))
      return (uint32_t)base;
  }
}

/* The legacy native-entry lookup is process-wide. Keep its precedence
 * separate from the ELF scopes below. Store names in one packed buffer so
 * lookups can check collisions without a node or allocation per symbol. */
struct ln64_export {
  uint64_t address;
  uint32_t name_offset;
  uint32_t hash;
};
_Static_assert(sizeof(struct ln64_export) == 16,
               "keep the naturally aligned export slot at 16 bytes");

struct ln64_export_index {
  struct ln64_export *entries;
  size_t capacity, count;
  char *names;
  size_t names_used, names_capacity;
};
static struct ln64_export_index export_index[2] = {
  [LN64_EXPORT_ARM32] = {.names_used = 1},
  [LN64_EXPORT_ARM64] = {.names_used = 1},
};

static uint32_t gnu_hash_bytes(const char *name, size_t length)
{
  const unsigned char *p = (const unsigned char *)name;
  uint32_t hash = 5381u;
  /* Four GNU hash steps, grouped to shorten the dependency chain on hash. */
  for (; length >= 4; length -= 4, p += 4)
    hash = hash * (33u * 33u * 33u * 33u) + p[0] * (33u * 33u * 33u) +
           p[1] * (33u * 33u) + p[2] * 33u + p[3];
  while (length--) hash = hash * 33u + *p++;
  return hash;
}

static size_t export_bucket(uint32_t hash, size_t capacity)
{
  return (hash ^ (hash >> 16)) & (capacity - 1);
}

static struct ln64_export *export_slot(struct ln64_export_index *index, const char *name, uint32_t hash)
{
  size_t bucket = export_bucket(hash, index->capacity);
  for (;;) {
    struct ln64_export *slot = &index->entries[bucket];
    if (!slot->name_offset ||
        (slot->hash == hash && !strcmp(name, index->names + slot->name_offset)))
      return slot;
    bucket = (bucket + 1) & (index->capacity - 1);
  }
}

static bool export_grow(struct ln64_export_index *index)
{
  if (index->capacity > SIZE_MAX / 2 / sizeof *index->entries) return false;
  const size_t capacity = index->capacity ? index->capacity * 2 : 128;
  struct ln64_export *table = calloc(capacity, sizeof *table);
  if (!table) return false;
  for (size_t i = 0; i < index->capacity; ++i) {
    const struct ln64_export slot = index->entries[i];
    if (!slot.name_offset) continue;
    size_t bucket = export_bucket(slot.hash, capacity);
    while (table[bucket].name_offset) bucket = (bucket + 1) & (capacity - 1);
    table[bucket] = slot;
  }
  free(index->entries);
  index->entries = table;
  index->capacity = capacity;
  return true;
}

bool ln64_export_add(enum ln64_export_abi abi, const char *name, uint64_t address, bool replace)
{
  struct ln64_export_index *index = &export_index[abi];
  const size_t name_length = strlen(name);
  const uint32_t hash = gnu_hash_bytes(name, name_length);
  if (!index->capacity && !export_grow(index)) return false;
  struct ln64_export *slot = export_slot(index, name, hash);
  if (slot->name_offset) {
    if (replace) slot->address = address;
    return true;
  }

  if (index->count >= index->capacity - index->capacity / 8) {
    if (!export_grow(index)) return false;
    slot = export_slot(index, name, hash);
  }
  const size_t length = name_length + 1;
  if (length > UINT32_MAX - index->names_used) return false;
  const size_t required = index->names_used + length;
  if (required > index->names_capacity) {
    const size_t growth = index->names_capacity / 2;
    size_t capacity = growth <= UINT32_MAX - index->names_capacity
                        ? index->names_capacity + growth : UINT32_MAX;
    if (capacity < required) capacity = required;
    if (capacity < 4096u) capacity = 4096u;
    char *names = realloc(index->names, capacity);
    if (!names) return false;
    index->names = names;
    index->names_capacity = capacity;
  }
  memcpy(index->names + index->names_used, name, length);
  *slot = (struct ln64_export){address, (uint32_t)index->names_used, hash};
  index->names_used = required;
  ++index->count;
  return true;
}

uint64_t ln64_export_address(enum ln64_export_abi abi, const char *name)
{
  struct ln64_export_index *index = &export_index[abi];
  if (!index->capacity || !name) return 0;
  const struct ln64_export *slot = export_slot(index, name, gnu_hash_bytes(name, strlen(name)));
  return slot->address;
}

size_t ln64_export_count(enum ln64_export_abi abi)
{
  return export_index[abi].count;
}

struct ln64_module {
  const char *filename;       /* basename within path */
  const char *soname;         /* into strtab, or path's basename */

  uint32_t    bias;           /* backing offset of virtual address 0, modulo 2^32 */
  uint32_t    low;            /* backing offset of the image's lowest page ... */
  uint64_t    low_vaddr;      /* ... and the address the file gives it (0: bias == low) */
  bool        is_global;      /* member of the global group */
  bool        is_main;        /* executable/main object: global-scope head */
  bool        elf32;         /* table layout; lookup rules are shared */
  bool        symbolic;       /* DF_SYMBOLIC / DF_1_SYMBOLIC */

  const Elf64_Sym *symtab;
  uint32_t         symtab_off;
  const char      *strtab;
  uint64_t         strsz;
  uint32_t         strtab_off;
  uint32_t init_fn, init_array;
  bool init_called;
  unsigned char java_load_state;
  int java_version;
  uint32_t needed_n; /* Dynamic entries fit in a 32-bit address space. */
  uint64_t init_array_size;

  /* DT_HASH */
  const uint32_t *bucket, *chain;
  uint32_t        nbucket, nchain;
  /* Bounds validated from DT_HASH, GNU hash and/or .dynsym section size. */
  uint32_t        sym_count;

  /* DT_GNU_HASH */
  const uint32_t *gnu_bucket, *gnu_chain;
  const uint64_t *gnu_bloom;
  uint32_t        gnu_nbucket, gnu_symoffset, gnu_bloom_size, gnu_bloom_shift;

  /* versioning */
  const uint16_t *versym;
  uint32_t        versym_count;
  const void     *verdef;
  const void     *verneed;
  uint32_t        verdefnum, verneednum;

  /* DT_NEEDED offsets become names once DT_STRTAB is known. */
  struct ln64_dependency {
    union { uint64_t offset; const char *name; };
    struct ln64_module *module;
  } *needed;
  struct ln64_module *global_next;
  struct ln64_module *scope_next;
  char path[];
};

void ln64_init(ln64_ptr_fn ptr, void *user)
{
  g_ptr = ptr;
  g_ptr_user = user;
}

static void *host(uint32_t off, size_t len)
{
  if (!g_ptr || !off) return NULL;
  return g_ptr(off, len, g_ptr_user);
}

/* ------------------------------------------------- section header bounds */

#define LN64_SHT_GNU_VERSYM 0x6fffffffU

bool ln64_parse_elf64_sections(ln64_elf_read_fn read, void *user,
                                uint64_t file_size,
                                uint64_t dynsym_vaddr, uint64_t versym_vaddr,
                                uint64_t strtab_vaddr,
                                struct ln64_section_bounds *out)
{
  if (!read || !out) return false;
  memset(out, 0, sizeof(*out));

  Elf64_Ehdr eh;
  if (!read(user, 0, &eh, sizeof(eh)) || eh.e_ident[EI_CLASS] != ELFCLASS64)
    return false;
  if (eh.e_shoff == 0 || eh.e_shentsize != sizeof(Elf64_Shdr))
    return false;

  Elf64_Shdr sh0;
  if (!read(user, eh.e_shoff, &sh0, sizeof(sh0)))
    return false;

  uint64_t shnum = eh.e_shnum;
  uint64_t shstrndx = eh.e_shstrndx;
  if (shnum == 0) {
    /* Extended numbering: section 0's sh_size carries the real count. */
    shnum = sh0.sh_size;
  }
  if (shstrndx == SHN_XINDEX) {
    /* Extended section-name string table index, independent of e_shnum.
     * This parser only matches section types/addresses, so an invalid name
     * table index must not discard otherwise valid .dynsym bounds. */
    shstrndx = sh0.sh_link;
  }
  (void)shstrndx;
  if (shnum == 0 || shnum > UINT32_MAX)
    return false;
  if (shnum > UINT64_MAX / sizeof(Elf64_Shdr))
    return false;
  const uint64_t table_bytes = shnum * sizeof(Elf64_Shdr);
  if (eh.e_shoff > UINT64_MAX - table_bytes ||
      eh.e_shoff + table_bytes > file_size)
    return false;

  Elf64_Shdr *shdrs = calloc((size_t)shnum, sizeof(*shdrs));
  if (!shdrs) return false;
  bool ok = read(user, eh.e_shoff, shdrs, (size_t)table_bytes);
  if (!ok) {
    free(shdrs);
    return false;
  }

  for (uint64_t i = 0; i < shnum; ++i) {
    const Elf64_Shdr *s = &shdrs[i];
    const uint64_t file_end = s->sh_offset + s->sh_size;
    const bool file_range = s->sh_offset <= UINT64_MAX - s->sh_size &&
                            file_end <= file_size;

    if (dynsym_vaddr != 0 && s->sh_type == SHT_DYNSYM &&
        s->sh_entsize == sizeof(Elf64_Sym) &&
        s->sh_addr == dynsym_vaddr && file_range &&
        s->sh_size % sizeof(Elf64_Sym) == 0 &&
        s->sh_size / sizeof(Elf64_Sym) <= UINT32_MAX) {
      const uint32_t count = (uint32_t)(s->sh_size / sizeof(Elf64_Sym));
      if (!out->has_dynsym || count > out->dynsym_count) {
        out->has_dynsym = true;
        out->dynsym_count = count;
        out->dynsym_addr = s->sh_addr;
        out->dynsym_offset = s->sh_offset;
        out->dynsym_size = s->sh_size;
      }
    }

    if (s->sh_type == LN64_SHT_GNU_VERSYM && s->sh_entsize == sizeof(uint16_t) &&
        (versym_vaddr == 0 || s->sh_addr == versym_vaddr) && file_range &&
        s->sh_size % sizeof(uint16_t) == 0 &&
        s->sh_size / sizeof(uint16_t) <= UINT32_MAX) {
      out->has_versym = true;
      out->versym_count = (uint32_t)(s->sh_size / sizeof(uint16_t));
      out->versym_addr = s->sh_addr;
    }

    if (s->sh_type == SHT_STRTAB &&
        (strtab_vaddr == 0 || s->sh_addr == strtab_vaddr) && file_range &&
        s->sh_size <= UINT64_MAX) {
      if (!out->has_strtab || s->sh_size > out->strtab_size) {
        out->has_strtab = true;
        out->strtab_addr = s->sh_addr;
        out->strtab_size = s->sh_size;
      }
    }
  }

  free(shdrs);
  return true;
}

static bool ln64_file_read(void *user, uint64_t offset, void *buffer, size_t length)
{
  FILE *f = (FILE *)user;
  if (fseeko(f, (off_t)offset, SEEK_SET) != 0) return false;
  return fread(buffer, 1, length, f) == length;
}

bool ln64_file_section_bounds(const char *path, uint64_t dynsym_vaddr,
                              uint64_t versym_vaddr, uint64_t strtab_vaddr,
                              struct ln64_section_bounds *out)
{
  if (!path || !out) return false;
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  uint64_t file_size = UINT64_MAX;
  if (fseeko(f, 0, SEEK_END) == 0) {
    const off_t end = ftello(f);
    if (end >= 0) file_size = (uint64_t)end;
    fseeko(f, 0, SEEK_SET);
  }
  const bool ok = ln64_parse_elf64_sections(ln64_file_read, f, file_size,
                                            dynsym_vaddr, versym_vaddr,
                                            strtab_vaddr, out);
  fclose(f);
  return ok;
}

void ln64_module_set_bounds(struct ln64_module *m, uint64_t sym_count,
                           uint64_t strsz, uint64_t versym_count)
{
  if (!m) return;
  m->sym_count = sym_count > UINT32_MAX ? UINT32_MAX : (uint32_t)sym_count;
  if (strsz && strsz <= UINT64_MAX) m->strsz = strsz;
  if (m->versym) {
    m->versym_count = versym_count > UINT32_MAX ? UINT32_MAX
                                                : (uint32_t)versym_count;
  } else {
    m->versym_count = 0;
  }
}

/* ---------------------------------------------------------------- hashing */

static uint32_t sysv_hash(const char *name)
{
  const unsigned char *p = (const unsigned char *)name;
  uint32_t h = 0, g;
  while (*p) {
    h = (h << 4) + *p++;
    g = h & 0xf0000000u;
    h ^= g >> 24;
    h &= ~g;
  }
  return h;
}

static uint32_t gnu_hash(const char *name)
{
  return gnu_hash_bytes(name, strlen(name));
}

/* ------------------------------------------------------------ versioning */

/* The version name a definition at `idx` carries in `m`, or NULL when the
 * image is unversioned.  `*hidden` says whether the definition is a
 * non-default (hidden) version, which only an explicit request may bind to. */
static const char *def_version(const struct ln64_module *m, uint32_t idx,
                               bool *hidden)
{
  *hidden = false;
  if (!m->versym || idx >= m->versym_count) return NULL;
  uint16_t v = m->versym[idx];
  *hidden = (v & LN64_VERSYM_HIDDEN) != 0;
  v &= (uint16_t)~LN64_VERSYM_HIDDEN;
  if (v <= LN64_VER_GLOBAL) return NULL;   /* local or unversioned-global */
  if (!m->verdef) return NULL;

  const uint8_t *p = (const uint8_t *)m->verdef;
  for (uint32_t i = 0; i < m->verdefnum; ++i) {
    const Elf64_Verdef *vd = (const Elf64_Verdef *)p;
    if (vd->vd_version == 0) break;
    if (vd->vd_ndx == v && vd->vd_cnt > 0) {
      const Elf64_Verdaux *aux =
        (const Elf64_Verdaux *)(p + vd->vd_aux);
      return m->strtab + aux->vda_name;
    }
    if (vd->vd_next == 0) break;
    p += vd->vd_next;
  }
  return NULL;
}

/* The version a *reference* at `idx` in `m` asks for, or NULL for none. */
static const char *ref_version(const struct ln64_module *m, uint32_t idx)
{
  if (!m->versym || idx == LN64_NO_VERSION || idx >= m->versym_count)
    return NULL;
  uint16_t v = m->versym[idx] & (uint16_t)~LN64_VERSYM_HIDDEN;
  if (v <= LN64_VER_GLOBAL) return NULL;

  /* An undefined reference names its version through DT_VERNEED. */
  if (m->verneed) {
    const uint8_t *p = (const uint8_t *)m->verneed;
    for (uint32_t i = 0; i < m->verneednum; ++i) {
      const Elf64_Verneed *vn = (const Elf64_Verneed *)p;
      if (vn->vn_version == 0) break;
      const uint8_t *ap = p + vn->vn_aux;
      for (uint32_t j = 0; j < vn->vn_cnt; ++j) {
        const Elf64_Vernaux *va = (const Elf64_Vernaux *)ap;
        if ((va->vna_other & (uint16_t)~LN64_VERSYM_HIDDEN) == v)
          return m->strtab + va->vna_name;
        if (va->vna_next == 0) break;
        ap += va->vna_next;
      }
      if (vn->vn_next == 0) break;
      p += vn->vn_next;
    }
  }
  /* A defined symbol carries its own version through DT_VERDEF; asking for
   * it (a self-reference under -Bsymbolic) is legitimate. */
  bool hidden;
  return def_version(m, idx, &hidden);
}

/* bionic's check_symbol_version, in the terms above: an unversioned request
 * takes any default (non-hidden) definition; a versioned request takes only
 * the matching version, and an unversioned definition satisfies it -- that is
 * what lets a versioned library link against one that has no versions. */
static bool version_ok(const struct ln64_module *m, uint32_t idx,
                       const char *want)
{
  bool hidden;
  const char *have = def_version(m, idx, &hidden);
  if (!want) return !hidden;
  if (!have) return true;
  return strcmp(have, want) == 0;
}

/* ----------------------------------------------------------- per-image find */

/* Normalize only the ELF32 layout; ELF64 entries remain zero-copy. */
static const Elf64_Sym *symbol_at(const struct ln64_module *m, uint32_t index,
                                  Elf64_Sym *converted)
{
  if (!m->symtab || index >= m->sym_count) return NULL;
  const size_t entry_size = m->elf32 ? sizeof(Elf32_Sym) : sizeof(Elf64_Sym);
  const uint64_t sym_off = (uint64_t)m->symtab_off +
                           (uint64_t)index * entry_size;
  if (sym_off > UINT32_MAX) return NULL;
  const void *entry = host((uint32_t)sym_off, entry_size);
  if (!entry) return NULL;
  if (!m->elf32) return (const Elf64_Sym *)entry;
  const Elf32_Sym *s = (const Elf32_Sym *)entry;
  *converted = (Elf64_Sym) {
    .st_name = s->st_name, .st_info = s->st_info,
                           .st_other = s->st_other, .st_shndx = s->st_shndx,
                                                    .st_value = s->st_value, .st_size = s->st_size
  };
  return converted;
}

static bool sym_usable(const Elf64_Sym *s)
{
  const unsigned char bind = ELF64_ST_BIND(s->st_info);
  /* A definition is only a definition if it has a section.  STB_LOCAL
   * symbols are not exported, however they got into .dynsym -- the old flat
   * map took them, which let one image's private helper answer another
   * image's import. */
  return s->st_shndx != SHN_UNDEF &&
         (bind == STB_GLOBAL || bind == STB_WEAK);
}

static const Elf64_Sym *find_gnu(const struct ln64_module *m, const char *name,
                                 uint32_t h, const char *want, Elf64_Sym *converted)
{
  const uint32_t width = m->elf32 ? 32u : 64u;
  const uint32_t word = (h / width) % m->gnu_bloom_size;
  const uint32_t b1 = h % width;
  const uint32_t b2 = (h >> m->gnu_bloom_shift) % width;
  const uint64_t bits = m->elf32 ? ((const uint32_t *)m->gnu_bloom)[word]
                        : m->gnu_bloom[word];
  if (!((bits >> b1) & (bits >> b2) & 1u)) return NULL;

  uint32_t n = m->gnu_bucket[h % m->gnu_nbucket];
  if (n == 0 || n < m->gnu_symoffset || n >= m->sym_count) return NULL;
  const uint32_t *chain = m->gnu_chain;
  for (;;) {
    if (n >= m->sym_count) break;
    const uint32_t c = chain[n - m->gnu_symoffset];
    if ((c | 1u) == (h | 1u)) {
      const Elf64_Sym *s = symbol_at(m, n, converted);
      if (s && (!m->strsz || s->st_name < m->strsz) &&
          !strcmp(m->strtab + s->st_name, name) && sym_usable(s) &&
          version_ok(m, n, want))
        return s;
    }
    if (c & 1u) break;   /* end of chain */
    ++n;
  }
  return NULL;
}

static const Elf64_Sym *find_sysv(const struct ln64_module *m, const char *name,
                                  uint32_t h, const char *want, Elf64_Sym *converted)
{
  const uint32_t limit = m->nchain ?
      (m->nchain < m->sym_count ? m->nchain : m->sym_count) : m->sym_count;
  for (uint32_t n = m->bucket[h % m->nbucket]; n != 0 && n < limit;
       n = m->chain[n]) {
    const Elf64_Sym *s = symbol_at(m, n, converted);
    if (!s || (m->strsz && s->st_name >= m->strsz)) continue;
    if (strcmp(m->strtab + s->st_name, name) != 0) continue;
    if (!sym_usable(s) || !version_ok(m, n, want)) continue;
    return s;
  }
  return NULL;
}

struct ln64_lookup_hashes {
  uint32_t gnu, sysv;
  bool have_gnu, have_sysv;
};

static const Elf64_Sym *mod_find(const struct ln64_module *m, const char *name,
                                struct ln64_lookup_hashes *hashes, const char *want,
                                Elf64_Sym *converted)
{
  if (!m->symtab || !m->strtab) return NULL;
  /* Calculate each hash only if the search reaches a module using its table.
   * A module with both tables uses GNU hashing. */
  if (m->gnu_bucket && m->gnu_nbucket) {
    if (!hashes->have_gnu) {
      hashes->gnu = gnu_hash(name);
      hashes->have_gnu = true;
    }
    return find_gnu(m, name, hashes->gnu, want, converted);
  }
  if (m->bucket && m->nbucket) {
    if (!hashes->have_sysv) {
      hashes->sysv = sysv_hash(name);
      hashes->have_sysv = true;
    }
    return find_sysv(m, name, hashes->sysv, want, converted);
  }
  return NULL;
}

/* --------------------------------------------------------------- registry */

static bool mods_push(struct ln64_module *m)
{
  struct linker64_vm_state *vm = linker64_vm();
  if (vm->mods_n == vm->mods_cap) {
    size_t cap = vm->mods_cap ? vm->mods_cap * 2 : 16;
    struct ln64_module **v = realloc(vm->mods, cap * sizeof *v);
    if (!v) return false;
    vm->mods = v;
    vm->mods_cap = cap;
  }
  vm->mods[vm->mods_n++] = m;
  /* Keep load order in mods for RTLD_NEXT, and lookup order here. */
  if (m->is_global) {
    struct ln64_module **at = &vm->globals;
    while (*at && (!m->is_main || (*at)->is_main)) at = &(*at)->global_next;
    m->global_next = *at;
    *at = m;
  }
  return true;
}

static const char *basename_of(const char *path)
{
  const char *s = strrchr(path, '/');
  return s ? s + 1 : path;
}

struct ln64_module *ln64_add_elf(const char *path, uint32_t load_bias,
                                 uint32_t dynamic_off, unsigned elf_class, bool is_global,
                                 bool is_main)
{
  if (!path || !dynamic_off) return NULL;

  if (elf_class != ELFCLASS32 && elf_class != ELFCLASS64) return NULL;
  const bool elf32 = elf_class == ELFCLASS32;
  const size_t dyn_size = elf32 ? sizeof(Elf32_Dyn) : sizeof(Elf64_Dyn);
  if (!host(dynamic_off, dyn_size)) return NULL;

  size_t length = strlen(path) + 1;
  if (length > SIZE_MAX - sizeof(struct ln64_module)) return NULL;
  struct ln64_module *m = calloc(1, sizeof *m + length);
  if (!m) return NULL;
  memcpy(m->path, path, length);
  m->filename = basename_of(m->path);
  m->bias = m->low = load_bias;
  m->elf32 = elf32;
  m->is_global = is_global;
  m->is_main = is_main;

  uint64_t soname_off = 0;
  uint32_t symtab_off = 0, strtab_off = 0, hash_off = 0, gnu_off = 0;
  uint32_t versym_off = 0, verdef_off = 0, verneed_off = 0;
  uint64_t symtab_vaddr = 0, strtab_vaddr = 0, versym_vaddr = 0;
  uint64_t flags = 0;
  size_t   needed_cap = 0;

  for (uint64_t offset = dynamic_off; offset <= UINT32_MAX; offset += dyn_size) {
    const void *entry = host((uint32_t)offset, dyn_size);
    if (!entry) break;
    Elf64_Dyn normalized;
    if (elf32) {
      const Elf32_Dyn *d = entry;
      normalized.d_tag = d->d_tag;
      normalized.d_un.d_val = d->d_un.d_val;
    } else normalized = *(const Elf64_Dyn *)entry;
    const Elf64_Dyn *e = &normalized;
    if (e->d_tag == DT_NULL) break;
    switch (e->d_tag) {
    case DT_INIT:
      if (e->d_un.d_ptr && e->d_un.d_ptr != (elf32 ? UINT32_MAX : UINT64_MAX))
        m->init_fn = (uint32_t)(load_bias + e->d_un.d_ptr);
      break;
    case DT_INIT_ARRAY:
      m->init_array = (uint32_t)(load_bias + e->d_un.d_ptr);
      break;
    case DT_INIT_ARRAYSZ:
      m->init_array_size = e->d_un.d_val;
      break;
    case DT_SYMTAB:
      symtab_vaddr = e->d_un.d_ptr;
      symtab_off  = (uint32_t)(load_bias + e->d_un.d_ptr);
      break;
    case DT_STRTAB:
      strtab_vaddr = e->d_un.d_ptr;
      strtab_off  = (uint32_t)(load_bias + e->d_un.d_ptr);
      break;
    case DT_STRSZ:
      m->strsz    = e->d_un.d_val;
      break;
    case DT_HASH:
      hash_off    = (uint32_t)(load_bias + e->d_un.d_ptr);
      break;
    case DT_GNU_HASH:
      gnu_off     = (uint32_t)(load_bias + e->d_un.d_ptr);
      break;
    case DT_VERSYM:
      versym_vaddr = e->d_un.d_ptr;
      versym_off  = (uint32_t)(load_bias + e->d_un.d_ptr);
      break;
    case DT_VERDEF:
      verdef_off  = (uint32_t)(load_bias + e->d_un.d_ptr);
      break;
    case DT_VERDEFNUM:
      m->verdefnum  = (uint32_t)e->d_un.d_val;
      break;
    case DT_VERNEED:
      verneed_off = (uint32_t)(load_bias + e->d_un.d_ptr);
      break;
    case DT_VERNEEDNUM:
      m->verneednum = (uint32_t)e->d_un.d_val;
      break;
    case DT_SONAME:
      soname_off  = e->d_un.d_val;
      break;
    case DT_FLAGS:
      flags       = e->d_un.d_val;
      break;
    case DT_SYMBOLIC:
      flags |= DF_SYMBOLIC;
      break;
    case DT_NEEDED:
      if (m->needed_n == needed_cap) {
        size_t cap = needed_cap ? needed_cap * 2 : 2;
        struct ln64_dependency *v = realloc(m->needed, cap * sizeof *v);
        if (!v) goto fail;
        m->needed = v;
        needed_cap = cap;
      }
      m->needed[m->needed_n++] = (struct ln64_dependency){.offset = e->d_un.d_val};
      break;
    default:
      break;
    }
  }

  m->symbolic = (flags & DF_SYMBOLIC) != 0;
  m->symtab_off = symtab_off;
  m->symtab = host(symtab_off, elf32 ? sizeof(Elf32_Sym) : sizeof(Elf64_Sym));
  m->strtab = host(strtab_off, 1);
  m->strtab_off = strtab_off;
  if (m->strtab)
    for (size_t i = 0; i < m->needed_n; ++i)
      m->needed[i].name = m->strtab + m->needed[i].offset;
  m->soname = (soname_off && m->strtab) ? m->strtab + soname_off
              : m->filename;

  if (hash_off) {
    const uint32_t *h = host(hash_off, 8);
    if (h) {
      m->nbucket = h[0];
      m->nchain  = h[1];
      m->bucket  = host(hash_off + 8u, (size_t)m->nbucket * 4u);
      m->chain   = host(hash_off + 8u + m->nbucket * 4u,
                        (size_t)m->nchain * 4u);
    }
  }
  if (gnu_off) {
    const uint32_t *h = host(gnu_off, 16);
    if (h) {
      m->gnu_nbucket     = h[0];
      m->gnu_symoffset   = h[1];
      m->gnu_bloom_size  = h[2];
      m->gnu_bloom_shift = h[3];
      if (m->gnu_nbucket && m->gnu_bloom_size) {
        m->gnu_bloom  = host(gnu_off + 16u,
                             (size_t)m->gnu_bloom_size * (elf32 ? 4u : 8u));
        uint32_t bo = gnu_off + 16u + m->gnu_bloom_size * (elf32 ? 4u : 8u);
        m->gnu_bucket = host(bo, (size_t)m->gnu_nbucket * 4u);
        m->gnu_chain  = host(bo + m->gnu_nbucket * 4u, 4u);
      }
    }
    if (!m->gnu_bloom || !m->gnu_bucket || !m->gnu_chain) {
      m->gnu_bucket = NULL;
      m->gnu_nbucket = 0;
    }
  }

  uint32_t gnu_count = 0;
  if (m->gnu_bucket && m->gnu_chain) {
    const uint32_t bloom_bytes =
        m->gnu_bloom_size * (elf32 ? 4u : 8u);
    const uint32_t chain_off = gnu_off + 16u + bloom_bytes +
                               m->gnu_nbucket * 4u;
    for (uint32_t bucket = 0; bucket < m->gnu_nbucket; ++bucket) {
      uint32_t n = m->gnu_bucket[bucket];
      if (!n || n < m->gnu_symoffset) continue;
      for (;;) {
        const uint64_t chain_addr =
            (uint64_t)chain_off +
            (uint64_t)(n - m->gnu_symoffset) * sizeof(uint32_t);
        if (chain_addr > UINT32_MAX) break;
        const uint32_t *chain_word = host((uint32_t)chain_addr,
                                          sizeof(uint32_t));
        if (!chain_word) break;
        if (n == UINT32_MAX) break;
        if (n + 1u > gnu_count) gnu_count = n + 1u;
        if (*chain_word & 1u) break;
        ++n;
      }
    }
  }
  m->sym_count = m->nchain > gnu_count ? m->nchain : gnu_count;

  if (versym_off) m->versym = host(versym_off, 2);
  m->versym_count = m->versym ? m->sym_count : 0;
  if (!elf32) {
    struct ln64_section_bounds sections;
    if (ln64_file_section_bounds(path, symtab_vaddr, versym_vaddr,
                                 strtab_vaddr, &sections)) {
      if (sections.has_dynsym && sections.dynsym_count >= m->sym_count)
        m->sym_count = sections.dynsym_count;
      if (sections.has_strtab && sections.strtab_size)
        m->strsz = sections.strtab_size;
      if (m->versym && sections.has_versym)
        m->versym_count = sections.versym_count;
    }
  }
  if (verdef_off) m->verdef = host(verdef_off, sizeof(Elf64_Verdef));
  if (verneed_off) m->verneed = host(verneed_off, sizeof(Elf64_Verneed));
  /* A version table without the definitions it indexes says nothing. */
  if (!m->verdef) m->verdefnum = 0;
  if (!m->verneed) m->verneednum = 0;

  if (!m->symtab || !m->strtab || (!m->bucket && !m->gnu_bucket)) {
    /* Nothing to look symbols up in.  Say so once: an image the emulator
     * cannot index is one whose imports will silently miss. */
    fprintf(stderr, "[ln64] %s: no usable symbol hash "
                    "(symtab=%d strtab=%d sysv=%d gnu=%d)\n",
            m->path, m->symtab != NULL, m->strtab != NULL,
            m->bucket != NULL, m->gnu_bucket != NULL);
  }

  if (mods_push(m)) return m;
fail:
  free(m->needed);
  free(m);
  return NULL;
}

struct ln64_module *ln64_add(const char *path, uint32_t load_bias,
                             uint32_t dynamic_off, bool is_global, bool is_main)
{
  return ln64_add_elf(path, load_bias, dynamic_off, ELFCLASS64, is_global, is_main);
}

/* A basename can precede another library's matching SONAME. */
static struct ln64_module *dependency_named(const struct linker64_vm_state *vm, const char *name)
{
  for (size_t i = 0; i < vm->mods_n; ++i) {
    struct ln64_module *m = vm->mods[i];
    if (!strcmp(m->soname, name) ||
        (m->soname != m->filename && !strcmp(m->filename, name))) return m;
  }
  return NULL;
}

void ln64_link_deps(void)
{
  struct linker64_vm_state *vm = linker64_vm();
  /* Many images request the same platform libraries. Remember hits and
   * misses for this pass only, so later loads and removals are visible. */
  enum { CACHE_SIZE = 32 };
  const struct ln64_dependency *cache[CACHE_SIZE] = {0};
  /* A relink may follow removal. Discard the old order without following
   * links through the removed image. */
  vm->scope_root = NULL;
  for (size_t i = 0; i < vm->mods_n; ++i) {
    struct ln64_module *m = vm->mods[i];
    m->scope_next = NULL;
    if (!m->strtab) continue;
    for (size_t k = 0; k < m->needed_n; ++k) {
      struct ln64_dependency *dep = &m->needed[k];
      /* A direct comparison is cheaper than hashing for tiny registries. */
      if (vm->mods_n <= 3) {
        dep->module = dependency_named(vm, dep->name);
        continue;
      }
      size_t slot = gnu_hash(dep->name) % CACHE_SIZE;
      const struct ln64_dependency *hit = cache[slot];
      if (hit && !strcmp(hit->name, dep->name)) dep->module = hit->module;
      else {
        dep->module = dependency_named(vm, dep->name);
        cache[slot] = dep;
      }
    }
  }
}

void ln64_remove(struct ln64_module *module)
{
  struct linker64_vm_state *vm = linker64_vm();
  if (!module) return;
  for (size_t i = 0; i < vm->mods_n; ++i) {
    if (vm->mods[i] != module) continue;
    memmove(vm->mods + i, vm->mods + i + 1,
            (vm->mods_n - i - 1) * sizeof *vm->mods);
    --vm->mods_n;
    if (module->is_global) {
      struct ln64_module **at = &vm->globals;
      while (*at && *at != module) at = &(*at)->global_next;
      if (*at) *at = module->global_next;
    }
    free(module->needed);
    free(module);
    ln64_link_deps();
    return;
  }
}

/* ----------------------------------------------------------------- lookup */

static bool symbol_covers(const Elf64_Sym *s, uint64_t address)
{
  const unsigned type = ELF64_ST_TYPE(s->st_info);
  const uint64_t start = s->st_value;
  return s->st_shndx != SHN_UNDEF && type != STT_TLS &&
    address >= start && address - start < s->st_size;
}

bool ln64_symbol_at_address(const struct ln64_module *m, uint32_t addr,
                            uint32_t *name, uint32_t *value)
{
  if (!m || addr < m->low) return false;
  uint64_t relative = m->low_vaddr + (addr - m->low);
  const uint32_t buckets = m->gnu_bucket ? m->gnu_nbucket : 1;
  uint32_t limit = m->sym_count;
  if (m->nchain && m->nchain < limit) limit = m->nchain;
  for (uint32_t i = 0; i < buckets; ++i) {
    uint32_t n = m->gnu_bucket ? m->gnu_bucket[i] : 0;
    if (m->gnu_bucket && (!n || n < m->gnu_symoffset)) continue;
    for (; n < limit; ++n) {
      Elf64_Sym converted;
      const Elf64_Sym *sym = symbol_at(m, n, &converted);
      if (!sym) break;
      uint64_t search = relative;
      if (m->elf32 && ELF64_ST_TYPE(sym->st_info) == STT_FUNC)
        search = (search & ~UINT64_C(1)) | (sym->st_value & 1u);
      if (sym->st_name && m->strsz && sym->st_name < m->strsz &&
          symbol_covers(sym, search)) {
        *name = m->strtab_off + sym->st_name;
        *value = m->bias + (uint32_t)sym->st_value;
        return true;
      }
      if (m->gnu_bucket &&
          (m->gnu_chain[n - m->gnu_symoffset] & 1u)) break;
    }
  }
  return false;
}

static bool take(const struct ln64_module *m, const Elf64_Sym *s,
                 const char *name, struct ln64_sym *out)
{
  out->value = (uint32_t)(m->bias + s->st_value);
  out->size  = (uint32_t)s->st_size;
  out->info  = s->st_info;
  out->other = s->st_other;
  out->name  = name;
  out->owner = (struct ln64_module *)m;
  return true;
}

/* Relocations repeatedly search from the same image. Cache only the
 * breadth-first order, never the contents of the live symbol tables.
 * As with relocation itself, the loading thread owns this per-VM list. */
static struct ln64_module *scope_after(struct ln64_module *root, struct ln64_module *current)
{
  /* A hit in the root needs no traversal or change of cached scope. */
  if (current != root) return current->scope_next;
  if (!root->needed_n) return NULL;
  struct linker64_vm_state *vm = linker64_vm();
  if (vm->scope_root == root) return root->scope_next;
  while (vm->scope_root) {
    struct ln64_module *m = vm->scope_root;
    vm->scope_root = m->scope_next;
    m->scope_next = NULL;
  }
  vm->scope_root = root;
  struct ln64_module *tail = root;
  for (struct ln64_module *m = root; m; m = m->scope_next) {
    for (size_t i = 0; i < m->needed_n; ++i) {
      struct ln64_module *dep = m->needed[i].module;
      /* Every queued image except the tail already has a successor. */
      if (!dep || dep == tail || dep->scope_next) continue;
      tail->scope_next = dep;
      tail = dep;
    }
  }
  return root->scope_next;
}

/* Main executable first, then the remaining globals in load order.
 * A whole-process lookup also searches local images in a final pass. */
static bool search_registry(const char *name, struct ln64_lookup_hashes *hashes,
                            const char *version, bool include_local, struct ln64_sym *out)
{
  struct linker64_vm_state *vm = linker64_vm();
  Elf64_Sym converted;
  for (struct ln64_module *m = vm->globals; m; m = m->global_next) {
    const Elf64_Sym *s = mod_find(m, name, hashes, version, &converted);
    if (s) return take(m, s, name, out);
  }
  if (!include_local) return false;
  for (size_t i = 0; i < vm->mods_n; ++i) {
    struct ln64_module *m = vm->mods[i];
    if (m->is_global) continue;
    const Elf64_Sym *s = mod_find(m, name, hashes, version, &converted);
    if (s) return take(m, s, name, out);
  }
  return false;
}

bool ln64_lookup(struct ln64_module *ref, const char *name,
                 uint32_t ref_sym_idx, struct ln64_sym *out)
{
  Elf64_Sym converted;
  if (!name || !*name || !out) return false;
  struct ln64_lookup_hashes hashes = {0};
  const char *want = ref ? ref_version(ref, ref_sym_idx) : NULL;

  /* 1. -Bsymbolic: the object asked to bind its own definitions locally. */
  if (ref && ref->symbolic) {
    const Elf64_Sym *s = mod_find(ref, name, &hashes, want, &converted);
    if (s) return take(ref, s, name, out);
  }

  /* 2. The global group. */
  if (search_registry(name, &hashes, want, false, out)) return true;

  /* 3. The referring object's local group, breadth-first from itself. */
  for (struct ln64_module *m = ref; m; m = scope_after(ref, m)) {
    if (m->is_global) continue;
    const Elf64_Sym *s = mod_find(m, name, &hashes, want, &converted);
    if (s) return take(m, s, name, out);
  }
  return false;
}

bool ln64_lookup_in(struct ln64_module *mod, const char *name,
                    struct ln64_sym *out)
{
  Elf64_Sym converted;
  if (!mod || !name || !out) return false;
  struct ln64_lookup_hashes hashes = {0};
  for (struct ln64_module *m = mod; m; m = scope_after(mod, m)) {
    const Elf64_Sym *s = mod_find(m, name, &hashes, NULL, &converted);
    if (s) return take(m, s, name, out);
  }
  return false;
}

/* Why a name is not found: how many symbols the image's live table holds and
 * what its hash chain for the name leads to.  A packed image fills its table in
 * after it is mapped, so this reads the table as it is now. */
void ln64_diagnose(struct ln64_module *m, const char *name)
{
  if (!m || !m->symtab || !m->strtab) return;
  uint32_t named = 0, defined = 0;
  uint32_t limit = m->sym_count;
  if (m->nchain && m->nchain < limit) limit = m->nchain;
  for (uint32_t i = 0; i < limit; ++i) {
    Elf64_Sym tmp;
    const Elf64_Sym *s = symbol_at(m, i, &tmp);
    if (!s) break;
    if (s->st_name && (!m->strsz || s->st_name < m->strsz) &&
        m->strtab[s->st_name]) ++named;
    if (s->st_shndx != SHN_UNDEF) ++defined;
  }

  fprintf(stderr, "[ln64] %s: %u/%u symbols named, %u defined; gnu nbucket=%u symoffset=%u bloom=%u\n",
          m->soname, named, limit, defined, m->gnu_nbucket, m->gnu_symoffset, m->gnu_bloom_size);
  if (m->gnu_bucket && m->gnu_nbucket) {
    const uint32_t gh = gnu_hash(name);
    uint32_t i = m->gnu_bucket[gh % m->gnu_nbucket];
    fprintf(stderr, "[ln64]   %s: hash=0x%08x bucket->%u\n", name, gh, i);
    for (int k = 0; i && k < 8 && i < m->sym_count; ++k, ++i) {
      if (i < m->gnu_symoffset) break;
      const uint32_t c = m->gnu_chain[i - m->gnu_symoffset];
      Elf64_Sym tmp;
      const Elf64_Sym *s = symbol_at(m, i, &tmp);
      if (!s) break;
      const char *sym_name = (!m->strsz || s->st_name < m->strsz)
                                 ? m->strtab + s->st_name : "<bad-name>";
      fprintf(stderr, "[ln64]     idx=%u chain=0x%08x st_name=%u shndx=%u value=0x%llx name=\"%.40s\"\n",
              i, c, s->st_name, s->st_shndx, (unsigned long long)s->st_value,
              sym_name);
      if (c & 1u) break;
    }
  }
}

bool ln64_lookup_global(const char *name, struct ln64_sym *out)
{
  if (!name || !out) return false;
  struct ln64_lookup_hashes hashes = {0};
  return search_registry(name, &hashes, NULL, true, out);
}

const char *ln64_module_path(const struct ln64_module *m)
{
  return m ? m->path : NULL;
}
const char *ln64_module_soname(const struct ln64_module *m)
{
  return m ? m->soname : NULL;
}
void ln64_module_set_low(struct ln64_module *m, uint32_t low, uint64_t low_vaddr)
{
  m->low = low;
  m->low_vaddr = low_vaddr;
}

uint32_t ln64_module_bias(const struct ln64_module *m)
{
  return m ? m->bias : 0u;
}

struct ln64_module *ln64_module_by_path(const char *path)
{
  struct linker64_vm_state *vm = linker64_vm();
  if (!path) return NULL;
  for (size_t i = 0; i < vm->mods_n; ++i)
    if (strcmp(vm->mods[i]->path, path) == 0) return vm->mods[i];
  return NULL;
}

struct ln64_module *ln64_module_by_soname(const char *soname)
{
  struct linker64_vm_state *vm = linker64_vm();
  if (!soname || !*soname) return NULL;
  for (size_t i = 0; i < vm->mods_n; ++i)
    if (!strcmp(vm->mods[i]->soname, soname)) return vm->mods[i];
  return NULL;
}

struct ln64_module *ln64_module_by_address(uint32_t address)
{
  struct linker64_vm_state *vm = linker64_vm();
  struct ln64_module *best = NULL;
  for (size_t i = 0; i < vm->mods_n; ++i)
    if (vm->mods[i]->low <= address && (!best || best->low < vm->mods[i]->low))
      best = vm->mods[i];
  return best;
}

bool ln64_lookup_next(struct ln64_module *caller, const char *name, struct ln64_sym *out)
{
  struct linker64_vm_state *vm = linker64_vm();
  Elf64_Sym converted;
  bool after = false;
  if (!caller || !name || !out) return false;
  struct ln64_lookup_hashes hashes = {0};
  for (size_t i = 0; i < vm->mods_n; ++i) {
    if (after) {
      const Elf64_Sym *symbol = mod_find(vm->mods[i], name, &hashes, NULL, &converted);
      if (symbol) return take(vm->mods[i], symbol, name, out);
    }
    if (vm->mods[i] == caller) after = true;
  }
  return false;
}

bool ln64_depends_on(struct ln64_module *module, const char *soname)
{
  if (!module || !soname) return false;
  for (struct ln64_module *m = module; m; m = scope_after(module, m)) {
    if (!strcmp(m->soname, soname)) return true;
    if (!m->strtab) continue;
    for (size_t k = 0; k < m->needed_n; ++k)
      if (!strcmp(m->needed[k].name, soname)) return true;
  }
  return false;
}

/* DT_INIT precedes DT_INIT_ARRAY for both ELF classes (bionic call_constructors). */
void ln64_mark_initialized(struct ln64_module *m)
{
  if (m) m->init_called = true;
}

bool ln64_call_init(struct ln64_module *m, ln64_init_fn call, void *user)
{
  if (!m || !call) return false;
  if (m->init_called) return true;
  m->init_called = true; /* guard recursive dlopen/constructor dependencies */
  for (size_t i = 0; i < m->needed_n; ++i) {
    struct ln64_module *dep = m->needed[i].module;
    if (dep && !ln64_call_init(dep, call, user)) return false;
  }
  if (m->init_fn && !call(m->init_fn, user)) return false;
  const size_t stride = m->elf32 ? 4u : 8u;
  if (!m->init_array) return true;
  for (uint64_t offset = 0; offset + stride <= m->init_array_size; offset += stride) {
    if (offset > UINT32_MAX - m->init_array) return false;
    const void *p = host(m->init_array + (uint32_t)offset, stride);
    if (!p) return false;
    uint64_t fn = 0;
    memcpy(&fn, p, stride);
    if (!fn || fn == (m->elf32 ? UINT32_MAX : UINT64_MAX)) continue;
    if (!call((uint32_t)fn, user)) return false;
  }
  return true;
}

/* ELF mapping and the Java VM's JNI_OnLoad notification are separate lifetimes. */
bool ln64_java_load_begin(struct ln64_module *module, int *version)
{
  if (!module) return true;
  if (module->java_load_state) {
    if (version) *version = module->java_version;
    return false;
  }
  module->java_load_state = 1; /* prevents same-loader recursive notification */
  module->java_version = 0;
  return true;
}
void ln64_java_load_end(struct ln64_module *module, int version)
{
  if (!module) return;
  module->java_version = version;
  module->java_load_state = 2;
}

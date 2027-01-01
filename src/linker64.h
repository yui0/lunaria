/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#ifndef LUNARIA_LINKER64_H
#define LUNARIA_LINKER64_H

/* Symbol scope for ELF32 and ELF64 guest images, as the Android dynamic linker
 * defines it.
 *
 * The emulator used to answer every relocation from one flat name -> address
 * map, with "the main library wins, otherwise whoever loaded first".  That is
 * not what a device does, and the difference is not academic:
 *
 *   - A definition is only visible to an object that has it *in scope*.  A
 *     flat map makes every definition in the process visible to everybody, so
 *     two libraries that each carry their own copy of a helper silently share
 *     one -- and which one they share depends on load order.
 *   - Interposition has a direction.  The global group is searched before the
 *     local group, so the executable and its dependencies interpose the
 *     libraries loaded later; a library's own definition does *not* win merely
 *     because it is its own, unless it was linked -Bsymbolic (DF_SYMBOLIC).
 *   - Symbol versioning decides which definition answers a versioned
 *     reference.  Without it, a real bionic libc.so (whose symbols are all
 *     versioned, and which carries several versions of the same name) cannot
 *     be linked against at all.
 *   - A modern platform library may ship DT_GNU_HASH only.  Looking symbols up
 *     through DT_HASH alone finds nothing in it.
 *
 * This module owns that: the set of loaded images, the scope each one sees,
 * and the lookup itself.  It does not map memory or apply relocations -- the
 * caller does that and asks here for the address a name resolves to.
 *
 * C11, no C++ in the interface: the loader is being moved to C.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ln64_module;

/* Guest memory access.  `off` is the 32-bit backing offset the emulator uses
 * for either guest class (ARM32 VA == off, AArch64 VA ==
 * 0x700000000000 | off); the call
 * returns a host pointer to at least `len` readable bytes, or NULL.  Every
 * table this module walks lives inside a mapped image, exactly as it does on
 * a device -- nothing is read out of the on-disk file. */
typedef void *(*ln64_ptr_fn)(uint32_t off, size_t len, void *user);

void ln64_init(ln64_ptr_fn ptr, void *user);

/* AArch64 image placement. A zero request takes the next available base. */
uint32_t ln64_reserve_image(uint64_t requested, uint32_t span,
                            uint32_t floor, uint32_t limit);

/* Legacy native-entry index, separate from Android's scoped ELF lookup.
 * Names and addresses stay in the index for the lifetime of the process. */
enum ln64_export_abi {
  LN64_EXPORT_ARM32,
  LN64_EXPORT_ARM64,
};
bool ln64_export_add(enum ln64_export_abi abi, const char *name, uint64_t address, bool replace);
uint64_t ln64_export_address(enum ln64_export_abi abi, const char *name);
size_t ln64_export_count(enum ln64_export_abi abi);

/* Compatibility entry point for ELF64. Register an image the loader has just mapped.  `dynamic_off` is the backing
 * offset of its PT_DYNAMIC contents (load_bias + p_vaddr).  `is_global` puts
 * the image in the global group -- true for the executable and everything
 * reachable from it, as the linker does for the main namespace.
 *
 * Returns NULL only on allocation failure or a dynamic section it cannot
 * parse; the caller can then fall back to its previous behaviour. */
struct ln64_module *ln64_add(const char *path, uint32_t load_bias,
                             uint32_t dynamic_off, bool is_global,
                             bool is_main);

/* Shared parser: elf_class is ELFCLASS32 or ELFCLASS64 from the ELF header. */
struct ln64_module *ln64_add_elf(const char *path, uint32_t load_bias,
                                 uint32_t dynamic_off, unsigned elf_class,
                                 bool is_global, bool is_main);

/* Bounds discovered from an ELF64 section header table. */
struct ln64_section_bounds {
  bool has_dynsym;
  uint32_t dynsym_count;
  uint64_t dynsym_addr;
  uint64_t dynsym_offset;
  uint64_t dynsym_size;
  bool has_versym;
  uint32_t versym_count;
  uint64_t versym_addr;
  bool has_strtab;
  uint64_t strtab_addr;
  uint64_t strtab_size;
};

typedef bool (*ln64_elf_read_fn)(void *user, uint64_t offset,
                                 void *buffer, size_t length);
bool ln64_parse_elf64_sections(ln64_elf_read_fn read, void *user,
                               uint64_t file_size,
                               uint64_t dynsym_vaddr, uint64_t versym_vaddr,
                               uint64_t strtab_vaddr,
                               struct ln64_section_bounds *out);
bool ln64_file_section_bounds(const char *path, uint64_t dynsym_vaddr,
                              uint64_t versym_vaddr, uint64_t strtab_vaddr,
                              struct ln64_section_bounds *out);
void ln64_module_set_bounds(struct ln64_module *m, uint64_t sym_count,
                            uint64_t strsz, uint64_t versym_count);

/* Resolve the DT_NEEDED names of every registered image against the images
 * registered so far, building the dependency graph the local groups are
 * walked over.  Cheap and idempotent; call it after each load. */
void ln64_link_deps(void);
/* Roll back an image whose relocation validation failed. */
void ln64_remove(struct ln64_module *module);

/* The result of a lookup. */
struct ln64_sym {
  uint32_t            value;    /* backing offset of the definition */
  uint32_t            size;
  uint8_t             info;     /* ELF64_ST_INFO */
  uint8_t             other;
  const char         *name;
  struct ln64_module *owner;
};

/* Resolve `name` as `ref` sees it: DF_SYMBOLIC first if set, then the global
 * group in load order, then `ref`'s local group breadth-first.  `ref_sym_idx`
 * is the index of the *reference* in `ref`'s own .dynsym, which is what
 * carries its version requirement; pass LN64_NO_VERSION when there is none to
 * express (a dlsym() by name, say).
 *
 * Returns true and fills `*out` when a global or weak definition is found. */
#define LN64_NO_VERSION 0xffffffffu
bool ln64_lookup(struct ln64_module *ref, const char *name,
                 uint32_t ref_sym_idx, struct ln64_sym *out);

/* Lookup restricted to one image and its dependencies, which is what
 * dlsym(handle, name) does. */
bool ln64_lookup_in(struct ln64_module *mod, const char *name,
                    struct ln64_sym *out);

/* Whole-process lookup with no reference object: the global group in load
 * order, then every other image in load order.  This is RTLD_DEFAULT. */
bool ln64_lookup_global(const char *name, struct ln64_sym *out);

const char *ln64_module_path(const struct ln64_module *m);
const char *ln64_module_soname(const struct ln64_module *m);
uint32_t    ln64_module_bias(const struct ln64_module *m);
/* For an image whose addresses do not start near 0: where its lowest page is
 * mapped and the address the file gives that page.  The bias then wraps. */
void        ln64_module_set_low(struct ln64_module *m, uint32_t low, uint64_t low_vaddr);
struct ln64_module *ln64_module_by_path(const char *path);
struct ln64_module *ln64_module_by_soname(const char *soname);
struct ln64_module *ln64_module_by_address(uint32_t address);
/* Resolve a defined dynamic symbol containing the address, as dladdr does.
 * Outputs are guest backing offsets, including the name in DT_STRTAB. */
bool ln64_symbol_at_address(const struct ln64_module *m, uint32_t addr,
                            uint32_t *name, uint32_t *value);
bool ln64_lookup_next(struct ln64_module *caller, const char *name, struct ln64_sym *out);
bool ln64_depends_on(struct ln64_module *module, const char *soname);

/* Execute mapped constructor pointers in Android order; callback handles the ISA. */
typedef bool (*ln64_init_fn)(uint32_t function_offset, void *user);
bool ln64_call_init(struct ln64_module *module, ln64_init_fn call, void *user);
/* Host-initialized platform providers must also be complete during dependency traversal. */
void ln64_mark_initialized(struct ln64_module *module);

/* Java loader notification is distinct from dlopen/DT_NEEDED mapping.
 * Calls are serialized by the loader/interpreter execution locks. */
bool ln64_java_load_begin(struct ln64_module *module, int *cached_version);
void ln64_java_load_end(struct ln64_module *module, int version);

void ln64_diagnose(struct ln64_module *module, const char *name);

#ifdef __cplusplus
}
#endif

#ifdef LUNA_ELF_NEEDED
#include <elf.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Android library leaves are bounded independently of the host filesystem. */
#define LUNA_GUEST_NAME_MAX 255
#define LUNA_NEEDED_MAX 64

/* Read each table once without widening 32-bit entries in memory. */
static void *elf_read_table(FILE *f, uint64_t offset, size_t count, size_t stride)
{
  if (!count || count > PTRDIFF_MAX / stride || offset > INT64_MAX) return NULL;
  size_t bytes = count * stride;
  if (bytes > 65536) {
    if (fseeko(f, 0, SEEK_END)) return NULL;
    off_t end = ftello(f);
    if (end < 0 || offset > (uint64_t)end || bytes > (uint64_t)end - offset) return NULL;
  }
  if (fseeko(f, (off_t)offset, SEEK_SET)) return NULL;
  void *table = malloc(bytes);
  if (table && fread(table, stride, count, f) != count) {
    free(table);
    return NULL;
  }
  return table;
}

static Elf64_Phdr elf_program_at(const void *table, bool elf32, size_t i)
{
  if (!elf32) return ((const Elf64_Phdr *)table)[i];
  const Elf32_Phdr *p = (const Elf32_Phdr *)table + i;
  return (Elf64_Phdr){ .p_type=p->p_type, .p_offset=p->p_offset,
                       .p_vaddr=p->p_vaddr, .p_filesz=p->p_filesz };
}

static Elf64_Dyn elf_dynamic_at(const void *table, bool elf32, size_t i)
{
  if (!elf32) return ((const Elf64_Dyn *)table)[i];
  const Elf32_Dyn *d = (const Elf32_Dyn *)table + i;
  return (Elf64_Dyn){ .d_tag = d->d_tag, .d_un.d_val = d->d_un.d_val };
}

/* Consume and close the stream before descending into child libraries. */
static int elf_read_needed(FILE *f, bool elf32, char *names[LUNA_NEEDED_MAX])
{
  Elf64_Ehdr eh = {0};
  void *ph = NULL;
  void *dyn = NULL;
  int count = 0;
  if (elf32) {
    Elf32_Ehdr h;
    if (fread(&h, sizeof h, 1, f) != 1) goto out;
    eh.e_phnum = h.e_phnum;
    eh.e_phoff = h.e_phoff;
  } else {
    if (fread(&eh, sizeof eh, 1, f) != 1) goto out;
  }
  ph = elf_read_table(f, eh.e_phoff, eh.e_phnum, elf32 ? sizeof(Elf32_Phdr) : sizeof(Elf64_Phdr));
  if (!ph) goto out;
  size_t dyn_size = elf32 ? sizeof(Elf32_Dyn) : sizeof(Elf64_Dyn);
  size_t ndyn = 0;
  for (size_t i = 0; i < eh.e_phnum; ++i) {
    Elf64_Phdr p = elf_program_at(ph, elf32, i);
    if (p.p_type != PT_DYNAMIC) continue;
    if (p.p_filesz > PTRDIFF_MAX) goto out;
    ndyn = p.p_filesz / dyn_size;
    dyn = elf_read_table(f, p.p_offset, ndyn, dyn_size);
    break;
  }
  if (!dyn) goto out;
  Elf64_Addr strtab_va = 0;
  for (size_t i = 0; i < ndyn; ++i) {
    Elf64_Dyn d = elf_dynamic_at(dyn, elf32, i);
    if (d.d_tag == DT_NULL) { ndyn = i; break; }
    if (d.d_tag == DT_STRTAB) strtab_va = d.d_un.d_ptr;
  }
  if (!strtab_va) goto out;
  Elf64_Off strtab_off = UINT64_MAX;
  for (size_t i = 0; i < eh.e_phnum; ++i) {
    Elf64_Phdr p = elf_program_at(ph, elf32, i);
    if (p.p_type != PT_LOAD || strtab_va < p.p_vaddr) continue;
    Elf64_Off delta = strtab_va - p.p_vaddr;
    if (delta >= p.p_filesz || delta > INT64_MAX || p.p_offset > INT64_MAX - delta) continue;
    strtab_off = p.p_offset + delta;
    break;
  }
  if (strtab_off == UINT64_MAX) goto out;
  /* Linkers usually place several dependency names next to one another. */
  char window[512];
  uint64_t start = 0;
  size_t available = 0;
  for (size_t i = 0; i < ndyn && count < LUNA_NEEDED_MAX; ++i) {
    Elf64_Dyn d = elf_dynamic_at(dyn, elf32, i);
    if (d.d_tag != DT_NEEDED || d.d_un.d_val > INT64_MAX - strtab_off) continue;
    uint64_t pos = strtab_off + d.d_un.d_val;
    if (pos < start || pos - start + LUNA_GUEST_NAME_MAX > available) {
      if (fseeko(f, (off_t)pos, SEEK_SET)) continue;
      start = pos;
      available = fread(window, 1, sizeof window, f);
    }
    size_t offset = pos - start;
    const char *name = window + offset;
    size_t limit = available - offset;
    if (limit > LUNA_GUEST_NAME_MAX) limit = LUNA_GUEST_NAME_MAX;
    size_t len = strnlen(name, limit);
    if (!len || (len == limit && limit < LUNA_GUEST_NAME_MAX)) continue;
    names[count] = malloc(len + 1);
    if (!names[count]) {
      while (count) free(names[--count]);
      count = -1;
      break;
    }
    memcpy(names[count], name, len);
    names[count][len] = 0;
    ++count;
  }
out:
  free(dyn);
  free(ph);
  fclose(f);
  return count;
}
#endif /* LUNA_ELF_NEEDED */

#endif /* LUNARIA_LINKER64_H */

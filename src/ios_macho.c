/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#define _GNU_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <stddef.h>
#include <fcntl.h>
#include <errno.h>
#ifdef __linux__
#include <linux/openat2.h>
#include <sys/syscall.h>
#endif
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stdint.h>
#include <stdatomic.h>
#include <time.h>
#include <string.h>

/* Inspect a mapped Mach-O executable without alignment or host endian assumptions. */
static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 |
           (uint32_t)p[1] << 8 | p[0];
}

static uint32_t read_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | p[3];
}

/* Select the ARMv7 executable slice. Output offsets refer to the original file. */
int ios_macho_armv7(const uint8_t *file, size_t size,
                    size_t *slice_offset, size_t *slice_size)
{
    size_t offset = 0, length = size;
    if (!file || !slice_offset || !slice_size || size < 8)
        return -1;
    if (read_be32(file) == 0xcafebabe) {
        uint32_t count = read_be32(file + 4);
        if (count > (size - 8) / 20)
            return -1;
        const uint8_t *arch = file + 8;
        for (uint32_t i = 0; ; ++i, arch += 20) {
            if (i == count)
                return -1;
            if (read_be32(arch) == 12 && (read_be32(arch + 4) & 0xffffff) == 9)
                break;
        }
        offset = read_be32(arch + 8);
        length = read_be32(arch + 12);
        if (offset > size || length > size - offset)
            return -1;
    }
    const uint8_t *header = file + offset;
    if (length < 28 || read_le32(header) != 0xfeedface ||
        read_le32(header + 4) != 12 || (read_le32(header + 8) & 0xffffff) != 9 ||
        read_le32(header + 12) != 2 || read_le32(header + 20) > length - 28)
        return -1;
    *slice_offset = offset;
    *slice_size = length;
    return 0;
}

/* The callback reserves vmsize bytes at vmaddr, copies filesize bytes and
 * zero-fills the remainder. A segment with protection 0 reserves a guard. */
typedef int (*ios_map_segment)(void *, uint32_t vmaddr, uint32_t vmsize,
                               uint32_t protection, const uint8_t *, uint32_t filesize,
                               uint32_t file_offset);

static uint8_t ios_main_uuid[16];
static char ios_proc_comm[16];
static uint64_t ios_process_uniqueid = 1; /* launchd is the first guest process */

int ios_macho_map_main(const uint8_t *file, size_t size, ios_map_segment map,
                       void *context, uint32_t *entry)
{
    size_t offset, length;
    if (!map || !entry || ios_macho_armv7(file, size, &offset, &length))
        return -1;
    const uint8_t *image = file + offset;
    const uint8_t *commands = image + 28;
    size_t command_size = read_le32(image + 20);
    uint32_t count = read_le32(image + 16);
    uint32_t text_address = 0, text_offset = 0, text_size = 0;
    uint32_t entry_offset = 0;
    int has_entry = 0;
    size_t pos = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (command_size - pos < 8)
            return -1;
        const uint8_t *cmd = commands + pos;
        uint32_t type = read_le32(cmd), bytes = read_le32(cmd + 4);
        if (bytes < 8 || bytes % 4 || bytes > command_size - pos)
            return -1;
        if (type == 1) { /* LC_SEGMENT */
            if (bytes < 56 || read_le32(cmd + 48) > (bytes - 56) / 68)
                return -1;
            uint32_t addr = read_le32(cmd + 24), extent = read_le32(cmd + 28);
            uint32_t start = read_le32(cmd + 32), used = read_le32(cmd + 36);
            if (start > length || used > length - start || used > extent ||
                (uint64_t)addr + extent > (UINT64_C(1) << 32))
                return -1;
            if (!memcmp(cmd + 8, "__TEXT", sizeof "__TEXT")) {
                text_address = addr;
                text_offset = start;
                text_size = used;
            }
        } else if (type == 0x1b && bytes != 24) { /* LC_UUID */
            return -1;
        } else if (type == 0xc || type == 0x20 || type == UINT32_C(0x80000018) ||
                   type == UINT32_C(0x8000001f) || type == UINT32_C(0x80000023)) {
            if (bytes < 24) return -1;
            uint32_t name_offset = read_le32(cmd + 8);
            if (name_offset < 24 || name_offset >= bytes || !cmd[name_offset] ||
                !memchr(cmd + name_offset, 0, bytes - name_offset))
                return -1;
        } else if (type == UINT32_C(0x80000022) || type == 0x22) {
            if (bytes != 48) return -1;
            for (size_t field = 8; field < 48; field += 8) {
                uint32_t start = read_le32(cmd + field);
                if (start > length || read_le32(cmd + field + 4) > length - start)
                    return -1;
            }
        } else if (type == UINT32_C(0x80000028)) { /* LC_MAIN */
            if (bytes < 24 || read_le32(cmd + 12) || has_entry)
                return -1;
            has_entry = 1;
            entry_offset = read_le32(cmd + 8);
        } else if (type == 0x21 && (bytes < 20 || read_le32(cmd + 16))) {
            return -1;
        }
        pos += bytes;
    }
    if (pos != command_size || !has_entry || entry_offset < text_offset ||
        entry_offset - text_offset >= text_size)
        return -1;
    for (pos = 0; pos < command_size; pos += read_le32(commands + pos + 4)) {
        const uint8_t *cmd = commands + pos;
        if (read_le32(cmd) == 1 &&
            map(context, read_le32(cmd + 24), read_le32(cmd + 28),
                read_le32(cmd + 44), image + read_le32(cmd + 32), read_le32(cmd + 36),
                read_le32(cmd + 32)))
            return -1;
    }
    *entry = text_address + (entry_offset - text_offset);
    return 0;
}

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <plist/plist.h>
#include <dirent.h>
#include <openssl/evp.h>
#include "ios_host.h"
#include "ios_objc.h"
extern void ios_foundation_init(void);
extern void ios_uikit_init(void);
extern void ios_gles1_init(void);
extern void ios_audio_register(void);
extern void ios_uikit_set_app_name(const char *);

struct zip;
extern struct zip *luna_archive_open(const char *);
extern void luna_archive_close(struct zip *);
extern const char *luna_archive_name(const struct zip *, size_t);
extern unsigned char *luna_archive_read(struct zip *, const char *, size_t *);

extern int arm_exec_a32_image_init(int (*)(uint32_t, uint32_t *, uint32_t *));
extern int arm_exec_a32_image_call(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, int *);
extern uint32_t arm_exec_malloc(uint32_t);
extern uint32_t arm_exec_strdup(const char *);
extern uint32_t arm_exec_read32(uint32_t);
extern int arm_exec_a32_image_segment(void *, uint32_t, uint32_t, uint32_t,
                                      const uint8_t *, uint32_t, uint32_t);

/* dyld encodes address deltas in the target's pointer width, including
 * backwards moves represented by a full-width unsigned LEB128. */
static int bind_leb(const uint8_t **cursor, const uint8_t *end, int sign,
                    uint64_t *result)
{
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 64 && *cursor < end; shift += 7) {
        unsigned b = *(*cursor)++;
        if (shift == 63 && b > 1 && !(sign && b == 0x7f)) return -1;
        value |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) {
            if (sign && (b & 0x40) && shift < 57)
                value |= UINT64_MAX << (shift + 7);
            *result = value;
            return 0;
        }
    }
    return -1;
}

struct ios_exports {
    const uint8_t *header;
    const char *install_name;
    const uint8_t *trie;
    size_t size;
    uint32_t base;
    unsigned init_started;
    const struct ios_exports *next;
};

static int ios_dependency_command(uint32_t type)
{
    return type == 12 || type == 0x80000018 || type == 0x8000001f ||
           type == 0x80000023 || type == 0x20;
}

static const struct ios_exports *ios_dependency(const struct ios_exports *libraries,
                                                const char *name)
{
    while (libraries && strcmp(libraries->install_name, name))
        libraries = libraries->next;
    return libraries;
}

static int ios_export_address(const struct ios_exports *, const char *, uint32_t *,
                              const struct ios_exports *, size_t);

static int ios_trie_address(const struct ios_exports *module, const char *symbol,
                              uint32_t *address, const struct ios_exports *libraries,
                              size_t remaining_images)
{
    if (!remaining_images) return 0;
    const char *original = symbol;
    if (!module || !module->size) return 0;
    const uint8_t *end = module->trie + module->size;
    const uint8_t *node = module->trie;
    size_t remaining = strlen(symbol);
    for (;;) {
        const uint8_t *p = node;
        uint64_t terminal;
        if (bind_leb(&p, end, 0, &terminal) || terminal > (size_t)(end - p)) return 0;
        if (!remaining) {
            const uint8_t *limit = p + terminal;
            uint64_t flags, value;
            if (bind_leb(&p, limit, 0, &flags)) return 0;
            if (flags & 8) {
                uint64_t ordinal;
                if (!module->header || bind_leb(&p, limit, 0, &ordinal) || !ordinal ||
                    !memchr(p, 0, limit - p)) return 0;
                const uint8_t *cmd = module->header + 28;
                for (uint32_t i = 0; i < read_le32(module->header + 16);
                     i++, cmd += read_le32(cmd + 4)) {
                    if (ios_dependency_command(read_le32(cmd)) && !--ordinal) {
                        const char *name = (const char *)cmd + read_le32(cmd + 8);
                        return ios_export_address(ios_dependency(libraries, name),
                            *p ? (const char *)p : original, address, libraries,
                            remaining_images - 1);
                    }
                }
                return 0;
            }
            if ((flags & ~UINT64_C(6)) ||
                bind_leb(&p, limit, 0, &value) || value > UINT32_MAX) return 0;
            *address = (uint32_t)value + ((flags & 2) ? 0 : module->base);
            return 1;
        }
        p += terminal;
        if (p == end) return 0;
        unsigned children = *p++;
        const uint8_t *child = NULL;
        while (children--) {
            const uint8_t *edge = p, *nul = memchr(p, 0, end - p);
            if (!nul || nul == edge) return 0;
            size_t n = (size_t)(nul - edge);
            p = nul + 1;
            uint64_t offset;
            if (bind_leb(&p, end, 0, &offset) || offset >= module->size) return 0;
            if (n <= remaining && !memcmp(symbol, edge, n)) {
                child = module->trie + offset;
                remaining -= n;
                symbol += n;
                break;
            }
        }
        if (!child) return 0;
        node = child;
    }
}

/* LC_REEXPORT_DYLIB exposes the dependency's public symbols through the
 * umbrella, including symbols with no entry in the umbrella's export trie. */
static int ios_export_address(const struct ios_exports *module, const char *symbol,
                              uint32_t *address, const struct ios_exports *libraries,
                              size_t remaining_images)
{
    if (!module || !remaining_images) return 0;
    if (ios_trie_address(module, symbol, address, libraries, remaining_images)) return 1;
    const uint8_t *cmd = module->header + 28;
    for (uint32_t i = 0; i < read_le32(module->header + 16); i++, cmd += read_le32(cmd + 4)) {
        if (read_le32(cmd) != 0x8000001f) continue;
        const char *name = (const char *)cmd + read_le32(cmd + 8);
        if (ios_export_address(ios_dependency(libraries, name), symbol, address,
                               libraries, remaining_images - 1)) return 1;
    }
    return 0;
}

extern void arm_exec_write32(uint32_t, uint32_t);

/* image has already passed ios_macho_map_main's command and range checks. */
static int ios_bind_image(const uint8_t *image, const struct ios_exports *dependencies)
{
    static int host_ready;
    if (!dependencies && !host_ready) { host_ready = 1; ios_foundation_init(); ios_uikit_init(); ios_gles1_init(); ios_audio_register(); ios_cxx_init(); }
    const uint8_t *segments[16] = {0}, *info = NULL;
    const uint8_t *cmd = image + 28;
    uint32_t count = read_le32(image + 16), libraries = 0, segment_count = 0;
    const char **names = calloc((size_t)count + 1, sizeof *names);
    if (!names) return -1;
    int status = -1;
    for (uint32_t i = 0; i < count; i++, cmd += read_le32(cmd + 4)) {
        uint32_t type = read_le32(cmd);
        if (type == 1 && segment_count < 16) segments[segment_count++] = cmd;
        if (type == 0x22 || type == 0x80000022) info = cmd;
        if (ios_dependency_command(type))
            names[++libraries] = (const char *)cmd + read_le32(cmd + 8);
    }
    if (!info) {
        if (!libraries && !(read_le32(image + 24) & 4)) status = 0;
        goto done;
    }
    struct ios_exports self = { .header = image, .trie = image + read_le32(info + 40),
                                .size = read_le32(info + 44) };
    for (unsigned i = 0; i < segment_count; i++)
        if (!read_le32(segments[i] + 32) && read_le32(segments[i] + 36))
            self.base = read_le32(segments[i] + 24);
    size_t image_count = 1;
    for (const struct ios_exports *lib = dependencies; lib; lib = lib->next)
        image_count++;
    /* Eagerly bind lazy pointers while all dependencies are mapped. */
    for (unsigned field = 16; field <= 32; field += 16) {
        const uint8_t *p = image + read_le32(info + field);
        const uint8_t *end = p + read_le32(info + field + 4);
        const char *symbol = NULL;
        unsigned type = 1, flags = 0;
        int ordinal = 0;
        const uint8_t *segment = NULL;
        uint32_t off = 0, addend = 0;
        while (p < end) {
            unsigned byte = *p++, imm = byte & 15;
            uint64_t val = 0, repeats = 1;
            uint32_t skip = 0;
            switch (byte >> 4) {
            case 0:
                if (field == 16) p = end;
                ordinal = 0;
                segment = NULL;
                symbol = NULL;
                off = addend = flags = 0;
                type = 1;
                continue;
            case 1: ordinal = imm; continue;
            case 2:
                if (bind_leb(&p, end, 0, &val) || val > INT_MAX) goto done;
                ordinal = (int)val; continue;
            case 3: ordinal = imm ? (int)imm - 16 : 0; continue;
            case 4: {
                const uint8_t *nul = memchr(p, 0, end - p);
                if (!nul) goto done;
                symbol = (const char *)p; flags = imm; p = nul + 1; continue;
            }
            case 5: type = imm; continue;
            case 6:
                if (bind_leb(&p, end, 1, &val)) goto done;
                addend = (uint32_t)val; continue;
            case 7:
                if (imm >= segment_count || bind_leb(&p, end, 0, &val) || val > UINT32_MAX)
                    goto done;
                segment = segments[imm]; off = (uint32_t)val; continue;
            case 8:
                if (bind_leb(&p, end, 0, &val)) goto done;
                off += (uint32_t)val; continue;
            case 9: break;
            case 10:
                if (bind_leb(&p, end, 0, &val)) goto done;
                skip = (uint32_t)val; break;
            case 11: skip = imm * 4; break;
            case 12:
                if (bind_leb(&p, end, 0, &repeats) || bind_leb(&p, end, 0, &val))
                    goto done;
                skip = (uint32_t)val; break;
            default: goto done;
            }
            if (!segment || !symbol || ordinal < -1 || ordinal > (int)libraries ||
                type < 1 || type > 3 || repeats > read_le32(segment + 28) / 4)
                goto done;
            uint32_t address = 0;
            const struct ios_exports *module = &self;
            if (ordinal > 0) {
                module = ios_dependency(dependencies, names[ordinal]);
            }
            /* Without a system cache, system imports are host-implemented. */
            int found = ordinal > 0 && !dependencies ? ios_host_resolve(symbol, &address)
                      : ios_export_address(module, symbol, &address, dependencies, image_count);
            if (!found && !(flags & 1)) {
                fprintf(stderr, "[ios] unresolved import %s from %s\n", symbol, ordinal > 0 ? names[ordinal] : "main executable");
                goto done;
            }
            while (repeats--) {
                if ((uint64_t)off + 4 > read_le32(segment + 28)) goto done;
                uint32_t slot = read_le32(segment + 24) + off;
                arm_exec_write32(slot, address + addend - (type == 3 ? slot : 0));
                off += 4 + skip;
            }
        }
    }
    status = 0;
done:
    free(names);
    return status;
}

/* Original single-file dyld shared cache used by 32-bit iOS. Image addresses
 * and exports are interpreted at the cache's preferred (zero-slide) address. */
struct ios_cache {
    uint8_t *bytes;
    size_t size;
    struct ios_exports *exports;
    const struct ios_exports *head;
};

static uint64_t read_le64(const uint8_t *p)
{
    return read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

static int cache_range(size_t size, uint64_t offset, uint64_t length)
{
    return offset <= size && length <= size - offset;
}

/* Version 2 encodes page-local pointer chains in the writable mapping.
 * Even at slide zero the chain bits must be removed and value_add applied. */
static int ios_cache_fixups(struct ios_cache *cache, const uint8_t *mapping)
{
    const uint8_t *data = cache->bytes;
    uint64_t off = read_le64(data + 56), len = read_le64(data + 64);
    if (!len) return 0;
    if (!cache_range(cache->size, off, len) || len < 4) return -1;
    const uint8_t *info = data + off;
    if (read_le32(info) == 1) return 0; /* v1 stores ordinary preferred pointers */
    if (read_le32(info) != 2 || len < 40) return -1;
    uint32_t page = read_le32(info + 4), starts = read_le32(info + 8);
    uint32_t count = read_le32(info + 12), extras = read_le32(info + 16);
    uint32_t extra_count = read_le32(info + 20), mask = read_le32(info + 24);
    uint32_t add = read_le32(info + 32), base = read_le32(mapping);
    if (!page || !mask || (mask & 3) || read_le32(info + 28) || read_le32(info + 36) ||
        (uint64_t)page * count > read_le64(mapping + 8) ||
        !cache_range(len, starts, 2ull * count) ||
        !cache_range(len, extras, 2ull * extra_count)) return -1;
    unsigned shift = 0;
    while (!(mask & (4u << shift))) shift++;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *start = info + starts + 2*i;
        unsigned entry = start[0] | (start[1] << 8);
        if (entry == 0x4000) continue;
        unsigned index = entry & 0x3fff, more = entry & 0x8000;
        do {
            if (more) {
                if (index >= extra_count) return -1;
                const uint8_t *extra = info + extras + 2*index++;
                entry = extra[0] | (extra[1] << 8);
                more = !(entry & 0x8000);
            }
            uint32_t at = 4u * (entry & 0x3fff);
            for (;;) {
                if ((uint64_t)at + 4 > page) return -1;
                uint32_t slot = base + i*page + at, raw = arm_exec_read32(slot);
                uint32_t delta = (raw & mask) >> shift, value = raw & ~mask;
                arm_exec_write32(slot, value ? value + add : 0);
                if (!delta) break;
                if (delta > page - at) return -1;
                at += delta;
            }
        } while (more);
    }
    return 0;
}

static uint32_t ios_shared_region;

static int ios_cache_open(struct ios_cache *cache, const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || st.st_size < 32 || (uintmax_t)st.st_size > SIZE_MAX) {
        close(fd);
        return -1;
    }
    cache->size = (size_t)st.st_size;
    uint8_t *data = mmap(NULL, cache->size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (data == MAP_FAILED) return -1;
    cache->bytes = data;
    if (memcmp(data, "dyld_v1", 7) ||
        (memcmp(data + 10, "armv7", 5) && memcmp(data + 9, "armv7", 5))) return -1;
    uint32_t maps = read_le32(data + 16), nmap = read_le32(data + 20);
    uint32_t images = read_le32(data + 24), count = read_le32(data + 28);
    if (!nmap || !count || !cache_range(cache->size, maps, (uint64_t)nmap * 32) ||
        !cache_range(cache->size, images, (uint64_t)count * 32)) return -1;
    for (uint32_t i = 0; i < nmap; i++) {
        const uint8_t *m = data + maps + (size_t)i * 32;
        uint64_t va = read_le64(m), size = read_le64(m + 8), off = read_le64(m + 16);
        if (va > UINT32_MAX || size > UINT32_MAX - va || off > UINT32_MAX ||
            !cache_range(cache->size, off, size) ||
            arm_exec_a32_image_segment((void *)path, va, size, read_le32(m + 28),
                                       data + off, size, off)) return -1;
    }
    if (maps >= 72 && read_le64(data + 64) &&
        (nmap < 2 || ios_cache_fixups(cache, data + maps + 32))) return -1;
    cache->exports = calloc(count, sizeof *cache->exports);
    if (!cache->exports) return -1;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *image = data + images + (size_t)i * 32;
        uint64_t address = read_le64(image);
        uint32_t name = read_le32(image + 24);
        if (name >= cache->size || !memchr(data + name, 0, cache->size - name)) return -1;
        const uint8_t *header = NULL;
        size_t available = 0;
        for (uint32_t j = 0; j < nmap; j++) {
            const uint8_t *m = data + maps + (size_t)j * 32;
            uint64_t delta = address - read_le64(m), size = read_le64(m + 8);
            if (delta >= size) continue;
            header = data + read_le64(m + 16) + delta;
            available = size - delta;
            break;
        }
        if (!header || available < 28 || read_le32(header) != 0xfeedface ||
            read_le32(header + 4) != 12 || read_le32(header + 20) > available - 28)
            return -1;
        struct ios_exports *module = cache->exports + i;
        module->install_name = (const char *)data + name;
        module->header = header;
        module->base = address;
        module->next = cache->head;
        cache->head = module;
        const uint8_t *cmd = header + 28, *end = cmd + read_le32(header + 20);
        for (uint32_t k = 0; k < read_le32(header + 16); k++) {
            if (end - cmd < 8) return -1;
            uint32_t type = read_le32(cmd), size = read_le32(cmd + 4);
            if (size < 8 || size > (size_t)(end - cmd)) return -1;
            if (ios_dependency_command(type)) {
                if (size < 24) return -1;
                uint32_t off = read_le32(cmd + 8);
                if (off < 24 || off >= size || !memchr(cmd + off, 0, size - off))
                    return -1;
            }
            if (type == 0x22 || type == 0x80000022) {
                if (size < 48) return -1;
                uint32_t off = read_le32(cmd + 40), len = read_le32(cmd + 44);
                if (!cache_range(cache->size, off, len)) return -1;
                module->trie = data + off;
                module->size = len;
            }
            cmd += size;
        }
        if (cmd != end) return -1;
    }
    ios_shared_region = read_le32(data + maps);
    return 0;
}

enum ios_port_kind { IOS_TASK, IOS_THREAD, IOS_HOST, IOS_REPLY, IOS_SYSTEM_CLOCK, IOS_CALENDAR_CLOCK, IOS_BOOTSTRAP, IOS_SEMAPHORE, IOS_DEFAULT_BANK_VOUCHER, IOS_RECEIVE, IOS_SERVICE, IOS_PORT_SET, IOS_MEMORY_ENTRY };
struct ios_port_member {
    uint32_t name;
    struct ios_port_member *next;
};
struct ios_queued_message {
    struct ios_queued_message *next;
    uint32_t size;
    uint8_t bytes[];
};
struct ios_port {
    struct ios_queued_message *first, *last;
    uint32_t queued;
    _Bool receive_transferred;
    struct ios_port_member *members;
    _Bool timer, signals_disabled, cancellation_disabled;
    enum ios_port_kind kind;
    uint32_t send_refs;
    uint64_t context;
    uint32_t options, queue_limit, thread_id;
    uint32_t memory_base, memory_size, memory_protection;
    uint32_t semaphore_count, semaphore_policy;
};
static struct ios_port *ios_ports;
static uint32_t ios_port_count, ios_port_capacity;
static uint32_t ios_debug_control_port;

static uint32_t ios_port_acquire(enum ios_port_kind kind)
{
    if (kind != IOS_MEMORY_ENTRY && kind != IOS_PORT_SET && kind != IOS_THREAD && kind != IOS_SERVICE && kind != IOS_RECEIVE && kind != IOS_REPLY && kind != IOS_SEMAPHORE) {
        for (uint32_t i = 0; i < ios_port_count; i++) {
            if (ios_ports[i].kind != kind || !ios_ports[i].send_refs) continue;
            if (ios_ports[i].send_refs < 65535) ios_ports[i].send_refs++;
            return ((i + 1) << 8) | 3;
        }
    }
    if (ios_port_count == ios_port_capacity) {
        uint32_t capacity = ios_port_capacity ? ios_port_capacity * 2 : 16;
        if (capacity > 0xffffff) return 0;
        struct ios_port *ports = realloc(ios_ports, capacity * sizeof *ports);
        if (!ports) return 0;
        ios_ports = ports;
        ios_port_capacity = capacity;
    }
    ios_ports[ios_port_count++] = (struct ios_port){.kind = kind, .send_refs = kind != IOS_REPLY, .queue_limit = 5};
    return (ios_port_count << 8) | 3;
}

extern const char *arm_exec_a32_image_region(uint32_t, uint32_t *, uint32_t *,
                                             uint32_t *, uint64_t *);
extern int arm_exec_a32_image_share(uint32_t, uint32_t, int, uint64_t);
extern int arm_exec_a32_image_map(uint32_t *, uint32_t, uint32_t, _Bool, uint32_t);

static uint32_t ios_vm_map(uint32_t *r, uint64_t align_mask, uint32_t flags, uint32_t prot)
{
    uint32_t port = r[0] >> 8, out = r[1];
    if (!port || port > ios_port_count || (r[0] & 255) != 3 ||
        ios_ports[port-1].kind != IOS_TASK || !ios_ports[port-1].send_refs)
        return 4;
    if (!out || out > UINT32_MAX - 7) return 1;
    uint64_t size = r[2] | ((uint64_t)r[3] << 32);
    uint32_t mask = (uint32_t)align_mask | 4095;
    if (!size || size > UINT32_MAX - 4095 || align_mask > UINT32_MAX ||
        (mask & (mask + 1)) || (flags & 0x00fffffe) || (prot & ~7u)) return 4;
    int anywhere = flags & 1;
    uint32_t addr = anywhere ? 0 : arm_exec_read32(out) & ~4095u;
    if ((!anywhere && arm_exec_read32(out + 4)) || arm_exec_a32_image_map(&addr,
        (uint32_t)(size + 4095) & ~4095u, mask, flags & 1, prot)) return 3;
    arm_exec_write32(out, addr);
    arm_exec_write32(out + 4, 0);
    return 0;
}

static int ios_port_is(uint32_t name, enum ios_port_kind kind)
{
    uint32_t index = name >> 8;
    return (name & 255) == 3 && index && index <= ios_port_count &&
           ios_ports[index - 1].kind == kind &&
           (kind == IOS_PORT_SET || ((kind == IOS_REPLY || kind == IOS_RECEIVE) ?
            !ios_ports[index-1].receive_transferred : ios_ports[index-1].send_refs));
}

/* Synchronous Mach RPC to the kernel host port. */
static int ios_host_rpc(uint32_t *r)
{
    uint32_t msg = r[0];
    if (r[1] != 3 || (r[2] < 24 || r[2] > 100) || msg > UINT32_MAX - 100 ||
        !ios_port_is(r[4], IOS_REPLY) || arm_exec_read32(msg + 12) != r[4])
        return -1;
    uint32_t id = arm_exec_read32(msg + 20);
    uint32_t dest = arm_exec_read32(msg + 8);
    uint32_t return_code = 0;
    if (id == 3825 && r[2] == 68 && ios_port_is(dest, IOS_TASK) &&
        arm_exec_read32(msg) == 0x80001513 && arm_exec_read32(msg+24) == 1 &&
        arm_exec_read32(msg+36) == (19u << 16) && !arm_exec_read32(msg+28)) {
        /* mach_make_memory_entry_64, named entry for an existing mapping */
        uint32_t permission = arm_exec_read32(msg+64);
        if (permission & ~0x00400007u) return -1;
        uint32_t address = arm_exec_read32(msg+56), size = arm_exec_read32(msg+48);
        uint32_t base, length, prot;
        uint64_t offset, end = ((uint64_t)address + size + 4095) & ~UINT64_C(4095);
        address &= ~4095u;
        if (arm_exec_read32(msg+52) || arm_exec_read32(msg+60) || !size ||
            !arm_exec_a32_image_region(address, &base, &length, &prot, &offset) ||
            end > (uint64_t)base + length) return_code = 1;
        else if ((permission & 7) & ~prot) return_code = 2;
        else {
            uint32_t name = ios_port_acquire(IOS_MEMORY_ENTRY);
            if (!name) return_code = 6;
            else {
                struct ios_port *entry = &ios_ports[(name >> 8)-1];
                entry->memory_base = address;
                entry->memory_size = end-address;
                entry->memory_protection = permission & 7;
                uint32_t reply[] = {0x80001200, 56, 0, r[4], 0, id+100,
                    1, name, 0, 17u << 16, 0, 1, entry->memory_size, 0, 0, 8};
                if (r[3] < sizeof reply) { r[0] = 0x10004004; return 0; }
                for (unsigned i = 0; i < sizeof reply/sizeof *reply; i++)
                    arm_exec_write32(msg+4*i, reply[i]);
                r[0] = 0;
                return 0;
            }
        }
        goto mig_status;
    }
    if (id == 4811 && r[2] == 100 && ios_port_is(dest, IOS_TASK) &&
        arm_exec_read32(msg) == 0x80001513 && arm_exec_read32(msg+24) == 1 &&
        arm_exec_read32(msg+36) == (19u << 16) && !arm_exec_read32(msg+28)) {
        /* mach_vm_map with a null memory object creates zero-filled pages.
         * Purgeable objects start nonvolatile. */
        uint32_t flags = arm_exec_read32(msg+72);
        uint32_t current = arm_exec_read32(msg+88), maximum = arm_exec_read32(msg+92);
        uint32_t map_args[] = {dest, msg+48, arm_exec_read32(msg+56), arm_exec_read32(msg+60)};
        uint64_t mask = arm_exec_read32(msg+64) | (uint64_t)arm_exec_read32(msg+68) << 32;
        if ((current & ~maximum) || (maximum & ~7u) || arm_exec_read32(msg+96) > 2)
            return_code = 4;
        else return_code = ios_vm_map(map_args, mask, flags & ~2u, current);
        uint32_t addr = arm_exec_read32(msg+48);
        uint32_t size = return_code ? 36 : 44;
        if (r[3] < size+8) { r[0] = 0x10004004; return 0; }
        uint32_t reply[] = {18u << 8, size, 0, r[4], 0, id+100, 0, 1,
                            return_code, addr, 0, 0, 8};
        reply[size/4] = 0;
        reply[size/4+1] = 8;
        for (unsigned i = 0; i < size/4+2; i++) arm_exec_write32(msg+4*i, reply[i]);
        r[0] = 0;
        return 0;
    }
    if (id == 3201 && r[2] == 36 && ios_port_is(dest, IOS_TASK) &&
        arm_exec_read32(msg) == 0x1513) { /* mach_port_type */
        uint32_t name = arm_exec_read32(msg+32), index = name >> 8, type = 0;
        if ((name & 255) == 3 && index && index <= ios_port_count) {
            const struct ios_port *port = &ios_ports[index-1];
            if (port->send_refs) type |= 1u << 16;
            if (!port->receive_transferred && (port->kind == IOS_RECEIVE || port->kind == IOS_REPLY)) type |= 1u << 17;
            if (port->kind == IOS_PORT_SET) type |= 1u << 19;
        }
        uint32_t size = type ? 40 : 36;
        if (r[3] < size + 8) { r[0] = 0x10004004; return 0; }
        uint32_t reply[] = {18u << 8, size, 0, r[4], 0, id+100, 0, 1,
                            type ? 0 : 15, type, 0, 8};
        reply[size/4] = 0;
        reply[size/4+1] = 8;
        for (unsigned i = 0; i < size/4+2; i++) arm_exec_write32(msg+4*i, reply[i]);
        r[0] = 0;
        return 0;
    }
    if (id == 3218 && r[2] >= 44 && ios_port_is(dest, IOS_TASK) &&
        arm_exec_read32(msg) == 0x1513 && arm_exec_read32(msg+36) == 1 &&
        (uint64_t)arm_exec_read32(msg+40) * 4 == r[2] - 44) { /* mach_port_set_attributes, LIMITS_INFO */
        uint32_t port = arm_exec_read32(msg+32);
        uint32_t limit = r[2] >= 48 ? arm_exec_read32(msg+44) : 0;
        if (!ios_port_is(port, IOS_RECEIVE)) return_code = 17;
        else if (r[2] < 48 || limit > 1024) return_code = 4;
        else ios_ports[(port >> 8)-1].queue_limit = limit;
    } else if (id == 3410 && r[2] == 52 && ios_port_is(dest, IOS_TASK) &&
        arm_exec_read32(msg) == 0x80001513 && arm_exec_read32(msg+24) == 1 &&
        arm_exec_read32(msg+36) == (19u << 16) && arm_exec_read32(msg+48) == 10) {
        uint32_t name = arm_exec_read32(msg+28);
        if (name && !ios_port_is(name, IOS_RECEIVE)) return -1;
        /* The task keeps a copy of the send right independently of the
         * caller's send urefs. Receive port identities remain stable. */
        ios_debug_control_port = name;
    } else if (id == 412 && r[2] == 40 && ios_port_is(dest, IOS_HOST) &&
        arm_exec_read32(msg) == 0x1513) {
        /* An ordinary host send right cannot be converted to host_priv_t. */
        return_code = 4; /* KERN_INVALID_ARGUMENT */
    } else if ((id == 3444 || id == 3445) && r[2] == 52 && ios_port_is(dest, IOS_TASK) &&
        arm_exec_read32(msg) == 0x80001513 && arm_exec_read32(msg + 24) == 1 &&
        arm_exec_read32(msg + 36) == 0x01000100) {
        uint32_t count = arm_exec_read32(msg + 48), size = arm_exec_read32(msg + 32);
        uint32_t address = arm_exec_read32(msg + 28);
        if ((uint64_t)count * 40 != size || (size && (!address || size-1 > UINT32_MAX-address)))
            return -1;
    } else if (id == 3447 && r[2] == 80 && ios_port_is(dest, IOS_TASK) &&
               arm_exec_read32(msg) == 0x1513) {
        /* Inline shared-cache image notification uses the same kdebug reply. */
    } else goto other_rpc;
mig_status:
    {
        if (r[3] < 44) { r[0] = 0x10004004; return 0; }
        /* XNU consumes dyld map/unmap notifications for kdebug. Without an
         * active UUID trace there is no persistent kernel image table. */
        uint32_t reply[] = {18u << 8, 36, 0, r[4], 0, id + 100, 0, 1, return_code, 0, 8};
        for (unsigned i = 0; i < sizeof reply / sizeof *reply; i++)
            arm_exec_write32(msg + 4*i, reply[i]);
        r[0] = 0;
        return 0;
    }
other_rpc:
    if (arm_exec_read32(msg) != 0x1513) return -1;
    if ((id == 206 && r[2] == 36 && ios_port_is(dest, IOS_HOST)) ||
        (id == 3409 && r[2] == 36 && ios_port_is(dest, IOS_TASK)) ||
        (id == 3418 && r[2] == 40 && ios_port_is(dest, IOS_TASK))) {
        if (r[3] < 48) { r[0] = 0x10004004; return 0; }
        uint32_t arg = arm_exec_read32(msg + 32), port;
        if (id == 3409) { /* task_get_special_port */
            switch (arg) {
            case 1: port = ios_port_acquire(IOS_TASK); break;
            case 2: port = ios_port_acquire(IOS_HOST); break;
            case 4: port = ios_port_acquire(IOS_BOOTSTRAP); break;
            case 10:
                port = ios_debug_control_port;
                if (port && ios_ports[(port >> 8)-1].send_refs < 65535)
                    ios_ports[(port >> 8)-1].send_refs++;
                break;
            default: return -1;
            }
        } else if (id == 206) {
            if (arg > 1) return -1;
            port = ios_port_acquire(arg ? IOS_CALENDAR_CLOCK : IOS_SYSTEM_CLOCK);
        } else {
            uint32_t value = arm_exec_read32(msg + 36);
            if (arg > 2 || value > INT32_MAX) return -1;
            port = ios_port_acquire(IOS_SEMAPHORE);
            if (port) {
                ios_ports[(port >> 8)-1].semaphore_count = value;
                ios_ports[(port >> 8)-1].semaphore_policy = arg;
            }
        }
        if (!port && !(id == 3409 && arg == 10)) return -1;
        uint32_t reply[] = {0x80001200, 40, 0, r[4], 0, id + 100,
                            1, port, 0, 17u << 16, 0, 8};
        for (unsigned i = 0; i < sizeof reply / sizeof *reply; i++)
            arm_exec_write32(msg + 4*i, reply[i]);
        r[0] = 0;
        return 0;
    }
    if (!ios_port_is(dest, IOS_HOST) || id != 200 || r[2] != 40 || arm_exec_read32(msg + 32) != 5) return -1;
    /* HOST_PRIORITY_INFO returns eight integer_t values in MIG array order. */
    static const uint32_t priorities[] = {80, 80, 64, 31, 0, 0, 0, 79};
    uint32_t count = arm_exec_read32(msg + 36);
    uint32_t size = count < 8 ? 36 : 72;
    if (r[3] < size + 8) {
        r[0] = 0x10004004; /* MACH_RCV_TOO_LARGE */
        return 0;
    }
    arm_exec_write32(msg, 18u << 8);
    arm_exec_write32(msg + 4, size);
    arm_exec_write32(msg + 8, 0);
    arm_exec_write32(msg + 12, r[4]);
    arm_exec_write32(msg + 16, 0);
    arm_exec_write32(msg + 20, 300);
    arm_exec_write32(msg + 24, 0);
    arm_exec_write32(msg + 28, 1); /* NDR, little-endian integers */
    arm_exec_write32(msg + 32, count < 8 ? 5 : 0);
    if (count >= 8) {
        arm_exec_write32(msg + 36, 8);
        for (unsigned i = 0; i < 8; i++) arm_exec_write32(msg + 40 + 4*i, priorities[i]);
    }
    arm_exec_write32(msg + size, 0);
    arm_exec_write32(msg + size + 4, 8);
    r[0] = 0;
    return 0;
}

extern void arm_exec_a32_set_thread_pointer(uint32_t);
extern uint32_t arm_exec_a32_stack_top(void);

struct ios_pthread_registration {
    uint32_t start, workqueue_start, size, tsd_offset;
    uint64_t queue_offset;
    uint32_t serialno_offset;
    int workqueue_open, kevent_delivery;
    int registered;
};

static struct ios_pthread_registration ios_pthread;

static uint32_t ios_register_threads(const uint32_t *r)
{
    if (ios_pthread.registered || r[2] > 65536) return 22;
    struct ios_pthread_registration reg = {
        .start = r[0], .workqueue_start = r[1], .size = r[2], .registered = 1,
        .queue_offset = r[5] | ((uint64_t)r[6] << 32)
    };
    if (r[3]) {
        uint8_t data[28] = {0};
        size_t n = r[4] < sizeof data ? r[4] : sizeof data;
        if (n && r[3] > UINT32_MAX - (n - 1)) return 22;
        for (size_t i = 0; i < n; i++) {
            uint32_t addr = r[3] + i;
            data[i] = arm_exec_read32(addr & ~3u) >> (8 * (addr & 3));
        }
        reg.queue_offset = read_le64(data + 8);
        if (read_le64(data) > 24 && read_le32(data + 24) < reg.size)
            reg.tsd_offset = read_le32(data + 24);
        memset(data, 0, 8);
        data[0] = sizeof data;
        memset(data + 16, 0, 8); /* No main-thread QoS policy installed. */
        for (size_t i = 0; i < n; i++) {
            uint32_t addr = r[3] + i, shift = 8 * (addr & 3);
            uint32_t word = arm_exec_read32(addr & ~3u);
            arm_exec_write32(addr & ~3u, (word & ~(255u << shift)) | ((uint32_t)data[i] << shift));
        }
    }
    ios_pthread = reg;
    return 0;
}

/* Guest descriptors have a private namespace. Zero denotes a free host slot. */
enum { ios_nofile_default = 256 };
static int ios_fds[ios_nofile_default];

static int ios_guest_path(uint32_t address, char *path)
{
    if (!address) return -14;
    for (size_t i = 0; ; i++) {
        if (i == 1024) return -63;
        if (i > UINT32_MAX - address) return -14;
        uint32_t at = address + i;
        path[i] = arm_exec_read32(at & ~3u) >> ((at & 3) * 8);
        if (!path[i]) break;
    }
    return 0;
}

static int ios_root_fd = -1;

static char ios_container_path[128];

static int ios_child_dir(int parent, const char *name)
{
    if (mkdirat(parent, name, 0700) && errno != EEXIST) return -1;
    return openat(parent, name, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
}

static int ios_install_data_container(const char *identifier)
{
    /* A stable name-based UUID keeps the app's data across launches. */
    static const uint8_t domain[16] = {0x6b,0xa7,0xb8,0x11,0x9d,0xad,0x11,0xd1,
                                      0x80,0xb4,0,0xc0,0x4f,0xd4,0x30,0xc8};
    uint8_t digest[20];
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    int ok = identifier && *identifier && md && EVP_DigestInit_ex(md, EVP_sha1(), NULL) &&
        EVP_DigestUpdate(md, domain, sizeof domain) && EVP_DigestUpdate(md, identifier, strlen(identifier)) &&
        EVP_DigestFinal_ex(md, digest, NULL);
    EVP_MD_CTX_free(md);
    if (!ok) return -1;
    digest[6] = (digest[6] & 15) | 0x50;
    digest[8] = (digest[8] & 63) | 0x80;
    char uuid[37], *out = uuid;
    for (unsigned i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) *out++ = '-';
        snprintf(out, 3, "%02X", digest[i]);
        out += 2;
    }
    const char *parts[] = {"private","var","mobile","Containers","Data","Application",uuid};
    int dir = dup(ios_root_fd);
    for (unsigned i = 0; dir >= 0 && i < sizeof parts / sizeof *parts; i++) {
        int child = ios_child_dir(dir, parts[i]);
        close(dir);
        dir = child;
    }
    if (dir < 0) return -1;
    const char *subdirs[] = {"Documents", "Library", "tmp"};
    for (unsigned i = 0; i < sizeof subdirs / sizeof *subdirs; i++) {
        int child = ios_child_dir(dir, subdirs[i]);
        if (child < 0) { close(dir); return -1; }
        close(child);
    }
    close(dir);
    snprintf(ios_container_path, sizeof ios_container_path,
             "/private/var/mobile/Containers/Data/Application/%s", uuid);
    return 0;
}

static int ios_root_open(const char *path, int flags)
{
#ifdef __linux__
    if (ios_root_fd >= 0) {
        struct open_how how = { .flags = (unsigned)flags | O_CLOEXEC,
                                .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS };
        return syscall(SYS_openat2, ios_root_fd, path, &how, sizeof how);
    }
#else
    (void)path; (void)flags;
#endif
    errno = ENOENT;
    return -1;
}

static uint8_t ios_fd_cloexec[ios_nofile_default];

static int ios_install_fd(int fd, int cloexec)
{
    size_t i = 0;
    while (i < ios_nofile_default && ios_fds[i]) i++;
    if (i == ios_nofile_default) { close(fd); return -24; }
    ios_fd_cloexec[i] = !!cloexec;
    ios_fds[i] = fd + 1;
    return (int)i;
}

static int ios_device_open(uint32_t address, uint32_t flags)
{
    char path[1024];
    int error = ios_guest_path(address, path);
    if (error) return error;
    if ((flags & 3) == 3 || (flags & ~(3u | 4u | 0x100u | 0x1000000u))) return -22;
    int mode = (flags & 3) | O_CLOEXEC | ((flags & 4) ? O_NONBLOCK : 0) |
               ((flags & 0x100) ? O_NOFOLLOW : 0);
    int fd;
    if (!strcmp(path, "/dev/random") || !strcmp(path, "/dev/urandom") ||
        !strcmp(path, "/dev/null") || !strcmp(path, "/dev/zero"))
        fd = open(path, mode);
    else if ((flags & 3) != 0) return -30;
    else fd = ios_root_open(path, mode);
    if (fd < 0) return errno == ELOOP ? -62 : -errno;
    return ios_install_fd(fd, flags & 0x1000000u);
}

#ifdef __linux__
static int ios_local_connect(const uint32_t *r)
{
    uint32_t slot = r[0], addr = r[1], len = r[2];
    if (slot >= ios_nofile_default || !ios_fds[slot]) return -9;
    if (!addr || addr > UINT32_MAX - len) return -14;
    if (len < 3 || len > 106) return -22;
    if (((arm_exec_read32(addr) >> 8) & 255) != 1) return -47;
    char path[105];
    size_t n = 0;
    while (n < len - 2) {
        uint32_t at = addr + 2 + n;
        path[n] = arm_exec_read32(at & ~3u) >> ((at & 3) * 8);
        if (!path[n]) break;
        n++;
    }
    path[n] = 0;
    if (!n) return -2;
    int endpoint = ios_root_open(path, O_PATH);
    if (endpoint < 0) return -errno;
    struct sockaddr_un local = {.sun_family = AF_UNIX};
    snprintf(local.sun_path, sizeof local.sun_path, "/proc/self/fd/%d", endpoint);
    int result = connect(ios_fds[slot]-1, (struct sockaddr *)&local, sizeof local);
    if (result < 0) result = errno == ECONNREFUSED ? -61 :
                             errno == ENOTSOCK ? -38 : -errno;
    close(endpoint);
    return result;
}
#endif

static void ios_copyout(uint32_t address, const uint8_t *buf, size_t n)
{
    for (size_t i = 0; i < n;) {
        uint32_t at = address + i;
        if (!(at & 3) && n-i >= 4) {
            arm_exec_write32(at, read_le32(buf+i));
            i += 4;
        } else {
            unsigned shift = (at & 3)*8;
            uint32_t word = arm_exec_read32(at & ~3u);
            arm_exec_write32(at & ~3u, (word & ~(255u << shift)) | ((uint32_t)buf[i++] << shift));
        }
    }
}

static uint32_t ios_sysctl_kernel(uint32_t *r, uint32_t mib)
{
    uint32_t out = r[2], lenp = r[3];
    if (r[4] || r[5]) return 1;
    if (!lenp || lenp > UINT32_MAX - 3) return 14;
    uint32_t top = arm_exec_a32_stack_top();
    uint8_t word[4] = {top, top >> 8, top >> 16, top >> 24};
    const uint8_t *value = word;
    size_t size = sizeof word;
    plist_t doc = NULL;
    uint32_t proc[492 / 4];
    if (mib == 14) { /* KERN_PROC_PID, ARMv7 user32_kinfo_proc */
        uint32_t pid = (uint32_t)getpid();
        memset(proc, 0, sizeof proc);
        proc[20/4] = 2; /* p_stat = SRUN */
        proc[24/4] = pid;
        proc[36/4] = top;
        memcpy((uint8_t *)proc+163, ios_proc_comm, sizeof ios_proc_comm);
        for (unsigned off = 280; off <= 292; off += 4) proc[off/4] = 501;
        proc[304/4] = 501; /* cr_uid */
        proc[308/4] = 1;
        proc[312/4] = 501;
        proc[416/4] = 1; /* e_ppid */
        proc[420/4] = pid;
        proc[428/4] = UINT32_MAX; /* no controlling terminal */
        value = (const uint8_t *)proc;
        size = arm_exec_read32(r[0]+12) == pid ? sizeof proc : 0;
    } else if (mib == 65) { /* KERN_OSVERSION */
        int fd = ios_root_open("/System/Library/CoreServices/SystemVersion.plist", O_RDONLY);
        if (fd < 0) return 2;
        struct stat st;
        if (!fstat(fd, &st) && st.st_size > 0 && st.st_size <= UINT32_MAX) {
            char *bytes = malloc(st.st_size);
            if (bytes && pread(fd, bytes, st.st_size, 0) == st.st_size)
                plist_from_memory(bytes, st.st_size, &doc, NULL);
            free(bytes);
        }
        close(fd);
        value = (const uint8_t *)plist_get_string_ptr(plist_dict_get_item(doc, "ProductBuildVersion"), NULL);
        if (!value) { plist_free(doc); return 2; }
        size = strlen((const char *)value) + 1;
    }
    uint32_t len = arm_exec_read32(lenp);
    size_t copied = out && len < size ? len : size;
    uint32_t error = 0;
    if (out && copied && copied - 1 > UINT32_MAX - out) error = 14;
    else {
        if (out) ios_copyout(out, value, copied);
        arm_exec_write32(lenp, copied);
        if (copied < size) error = 12;
    }
    plist_free(doc);
    return error;
}


#ifdef __linux__
static ssize_t ios_fd_path(int fd, char *path, size_t size)
{
    char proc[48];
    snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(proc, path, size);
    if (n < 0) return -errno;
    if ((size_t)n == size) return -63;
    path[n] = 0;
    return n;
}

static int ios_getpath(uint32_t *r)
{
    uint32_t slot = r[0];
    if (slot >= ios_nofile_default || !ios_fds[slot]) return -9;
    char path[PATH_MAX], root[PATH_MAX];
    ssize_t n = ios_fd_path(ios_fds[slot]-1, path, sizeof path);
    if (n < 0) return (int)n;
    const char *guest = path;
    if (strncmp(path, "/dev/", 5)) {
        ssize_t prefix = ios_fd_path(ios_root_fd, root, sizeof root);
        if (prefix < 0 || strncmp(path, root, prefix) ||
            (path[prefix] && path[prefix] != '/')) return -2;
        guest = path[prefix] ? path + prefix : "/";
    }
    size_t len = strlen(guest) + 1;
    if (len > 1024) return -63;
    if (!r[2] || r[2] > UINT32_MAX - (len - 1)) return -14;
    ios_copyout(r[2], (const uint8_t *)guest, len);
    return 0;
}
#endif

static int ios_stat64(const uint32_t *r)
{
    if (!r[1] || r[1] > UINT32_MAX - 107) return -14;
    struct stat st;
    int fd, error;
    if (r[12] == 339) {
        uint32_t slot = r[0];
        if (slot >= ios_nofile_default || !ios_fds[slot]) return -9;
        fd = ios_fds[slot] - 1;
    } else {
        char path[1024];
        error = ios_guest_path(r[0], path);
        if (error) return error;
#ifdef __linux__
        fd = ios_root_open(path, O_PATH);
#else
        fd = ios_root_open(path, O_RDONLY);
#endif
        if (fd < 0) return -errno;
    }
    error = fstat(fd, &st) < 0 ? -errno : 0;
    if (r[12] != 339) close(fd);
    if (error) return error;
    uint32_t words[27] = {
        st.st_dev, (uint16_t)st.st_mode | ((uint32_t)(uint16_t)st.st_nlink << 16),
        st.st_ino, (uint64_t)st.st_ino >> 32, st.st_uid, st.st_gid, st.st_rdev,
        st.st_atim.tv_sec, st.st_atim.tv_nsec, st.st_mtim.tv_sec, st.st_mtim.tv_nsec,
        st.st_ctim.tv_sec, st.st_ctim.tv_nsec, 0, 0,
        st.st_size, (uint64_t)st.st_size >> 32, st.st_blocks, (uint64_t)st.st_blocks >> 32,
        st.st_blksize
    };
    for (unsigned i = 0; i < 27; i++) arm_exec_write32(r[1] + i*4, words[i]);
    return 0;
}

static void ios_copy_from_guest(uint8_t *dst, uint32_t addr, uint32_t size)
{
    while (size) {
        unsigned skip = addr & 3;
        unsigned count = 4 - skip;
        if (count > size) count = size;
        uint32_t word = arm_exec_read32(addr & ~3u) >> (skip * 8);
        for (unsigned i = 0; i < count; i++, word >>= 8)
            *dst++ = (uint8_t)word;
        addr += count;
        size -= count;
    }
}

static int ios_writev(const uint32_t *r)
{
    if (r[0] >= ios_nofile_default || !ios_fds[r[0]]) return -9;
    if (!r[2] || r[2] > 1024) return -22;
    if (!r[1] || (uint64_t)r[1]+8*r[2] > UINT64_C(1)<<32) return -14;
    size_t size = 0;
    for (unsigned i = 0; i < r[2]; i++) {
        uint32_t len = arm_exec_read32(r[1]+8*i+4);
        if (len > INT32_MAX-size) return -22;
        size += len;
    }
    uint8_t *buf = malloc(size ? size : 1);
    if (!buf) return -12;
    size_t used = 0;
    for (unsigned i = 0; i < r[2]; i++) {
        uint32_t src = arm_exec_read32(r[1]+8*i);
        uint32_t len = arm_exec_read32(r[1]+8*i+4);
        if (len > size-used || (len && (!src || len-1 > UINT32_MAX-src))) {
            free(buf);
            return -14;
        }
        ios_copy_from_guest(buf+used, src, len);
        used += len;
    }
    ssize_t n = write(ios_fds[r[0]]-1, buf, used);
    int result = n < 0 ? (errno == EAGAIN ? -35 : -errno) : (int)n;
    free(buf);
    return result;
}

static int ios_device_io(uint32_t *r, int closing)
{
    uint32_t slot = r[0];
    if (slot >= ios_nofile_default || !ios_fds[slot]) return -9;
    int fd = ios_fds[slot] - 1;
    if (closing) {
        ios_fds[slot] = 0;
        return close(fd) < 0 ? -errno : 0;
    }
    uint8_t buf[4096];
    if (r[2] && (!r[1] || r[2]-1 > UINT32_MAX-r[1])) return -14;
    size_t length = r[2] > sizeof buf ? sizeof buf : r[2];
    ssize_t n;
    if (r[12] == 153 || r[12] == 414) {
        int64_t offset = (int64_t)(int32_t)r[4] * INT64_C(4294967296) + r[3];
        n = pread(fd, buf, length, offset);
    } else n = read(fd, buf, length);
    if (n < 0) return errno == EAGAIN ? -35 : -errno;
    ios_copyout(r[1], buf, (size_t)n);
    return (int)n;
}



/* The image arena is resident. MADV_FREE permits the VM to retain its
 * contents until memory pressure; it does not require an immediate purge. */
extern void arm_exec_a32_image_deallocate(uint32_t, uint64_t);
extern int arm_exec_a32_image_thread(uint32_t, uint32_t, const uint32_t *, uint32_t);
extern uint32_t arm_exec_a32_image_tid(void);
static uint32_t ios_current_thread_port(int acquire_send)
{
    uint32_t tid = arm_exec_a32_image_tid();
    for (uint32_t j = ios_port_count; j > 0; j--) {
        struct ios_port *port = &ios_ports[j-1];
        if (port->kind != IOS_THREAD || port->thread_id != tid) continue;
        if (acquire_send && port->send_refs < 65535) port->send_refs++;
        return (j << 8) | 3;
    }
    uint32_t name = ios_port_acquire(IOS_THREAD);
    if (name) {
        struct ios_port *port = &ios_ports[(name >> 8)-1];
        port->thread_id = tid;
        port->send_refs = acquire_send;
    }
    return name;
}

extern int arm_exec_a32_image_protect(uint32_t, uint32_t, uint32_t);

/* A one-way send completes once the receiving port owns the message. */
struct ios_bootstrap_message {
    struct ios_bootstrap_message *next;
    uint32_t id, voucher, size;
    unsigned char data[];
};
static struct ios_bootstrap_message *ios_bootstrap_head, **ios_bootstrap_tail = &ios_bootstrap_head;
static unsigned ios_bootstrap_count;



/* libxpc v5 dictionaries store padded NUL-terminated keys followed by
 * typed values. Containers carry their byte length, including the count. */
static struct ios_bootstrap_message *ios_domain_images;
static int ios_domain_active;

/* Index system MachServices once, including names that differ from the job label. */
static plist_t ios_services;

static int ios_load_services(void)
{
    int fd = ios_root_open("/System/Library/LaunchDaemons", O_DIRECTORY | O_RDONLY);
    if (fd < 0) return -1;
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return -1; }
    plist_t index = plist_new_dict();
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        size_t length = strlen(entry->d_name);
        if (length < 7 || strcmp(entry->d_name+length-6, ".plist")) continue;
        int job = openat(fd, entry->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (job < 0) continue;
        struct stat st;
        if (!fstat(job, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= UINT32_MAX) {
            void *bytes = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, job, 0);
            if (bytes != MAP_FAILED) {
                plist_t config = NULL;
                plist_from_memory(bytes, st.st_size, &config, NULL);
                plist_t services = plist_dict_get_item(config, "MachServices");
                if (plist_get_node_type(services) == PLIST_DICT) {
                    plist_dict_iter iter = NULL;
                    plist_dict_new_iter(services, &iter);
                    for (;;) {
                        char *name = NULL;
                        plist_t value = NULL;
                        plist_dict_next_item(services, iter, &name, &value);
                        if (!name) break;
                        plist_dict_set_item(index, name, plist_new_uint(0));
                        plist_mem_free(name);
                    }
                    plist_mem_free(iter);
                }
                plist_free(config);
                munmap(bytes, st.st_size);
            }
        }
        close(job);
    }
    closedir(dir);
    ios_services = index;
    return 0;
}

/* The process workqueue kqueue owns its event registrations. */
struct ios_knote {
    uint64_t ident;
    uint8_t event[72];
    uint32_t fflags;
    int active, disabled;
    struct ios_knote *next;
};
static struct ios_knote *ios_workq_events;

static uint32_t ios_notify_pid(void)
{
    return getpid() == 2 ? 3 : 2;
}

static int ios_workq_kevent(const uint32_t *r, int *result)
{
    uint32_t options = arm_exec_read32(r[13]+28);
    if (r[0] != UINT32_MAX || (options & ~3u) != 0x20 || !ios_pthread.workqueue_open)
        return -1;
    if ((uint64_t)r[2]*72 + r[1] > UINT32_MAX || (uint64_t)r[4]*72 + r[3] > UINT32_MAX) {
        *result = -14;
        return 0;
    }
    for (unsigned i = 0; i < r[2]; i++) {
        uint8_t event[72];
        ios_copy_from_guest(event, r[1]+i*72, sizeof event);
        uint64_t ident = read_le64(event);
        uint32_t filter_flags = read_le32(event+8);
        uint32_t flags = filter_flags >> 16, input = read_le32(event+24);
        int16_t filter = (int16_t)filter_flags;
        if (filter == -8) { /* EVFILT_MACHPORT */
            if (ident > UINT32_MAX || !ios_port_is((uint32_t)ident, IOS_RECEIVE))
                return -1;
        } else if (filter == -5) { /* EVFILT_PROC: process exit subscription */
            if (input & ~0x80000000u) return -1;
            if (ident != (uint32_t)getpid() && ident != ios_notify_pid() && ident != 1) {
                *result = -3;
                return 0;
            }
        } else if (filter != -10) return -1;
        if (flags & ~0x3bfu) return -1;
        struct ios_knote **slot = &ios_workq_events;
        while (*slot) {
            const uint8_t *old = (*slot)->event;
            if ((*slot)->ident == ident && (int16_t)read_le32(old+8) == filter &&
                (!(flags & 0x100) || read_le64(old+16) == read_le64(event+16))) break;
            slot = &(*slot)->next;
        }
        struct ios_knote *note = *slot;
        if (!note) {
            if (!(flags & 1) || (flags & 2)) { *result = -2; return 0; }
            note = calloc(1, sizeof *note);
            if (!note) { *result = -12; return 0; }
            note->ident = ident;
            *slot = note;
        }
        if (flags & 2) {
            *slot = note->next;
            free(note);
            continue;
        }
        if (flags & 1) memcpy(note->event, event, sizeof event);
        if (flags & 4) note->disabled = 0;
        if (flags & 8) note->disabled = 1;
        if (filter != -10) continue;
        uint32_t bits = input & 0xffffff;
        switch (input >> 30) {
        case 1: note->fflags &= bits; break;
        case 2: note->fflags |= bits; break;
        case 3: note->fflags = bits; break;
        }
        if (input & 0x01000000) note->active = 1;
    }
    unsigned n = 0;
    struct ios_knote **slot = &ios_workq_events;
    while (*slot && n < r[4] && !(options & 2)) {
        struct ios_knote *note = *slot;
        if (note->active && !note->disabled) {
            uint32_t dst = r[3]+72*n++;
            ios_copyout(dst, note->event, 72);
            arm_exec_write32(dst+24, note->fflags);
            uint32_t flags = read_le32(note->event+8) >> 16;
            if (flags & 0x10) { *slot = note->next; free(note); continue; }
            if (flags & 0x20) note->active = 0;
        }
        slot = &note->next;
    }
    *result = (int)n;
    return 0;
}

static unsigned ios_xpc_domain_routine(const uint8_t *p, size_t len, const char **service)
{
    if (len < 20 || read_le32(p) != 0x58504321 || read_le32(p+4) != 5 ||
        read_le32(p+8) != 0xf000 || read_le32(p+12) < 4 || read_le32(p+12) > len-16) return 0;
    uint32_t count = read_le32(p+16);
    const uint8_t *end = p + 16 + read_le32(p+12);
    uint64_t subsystem = 0, routine = 0, domain = 0, handle = 0;
    int paths = -1;
    p += 20;
    while (count--) {
        const char *key = (const char *)p;
        const uint8_t *nul = memchr(p, 0, end-p);
        if (!nul) return 0;
        size_t padded = ((size_t)(nul-p)+4) & ~(size_t)3;
        if (padded > (size_t)(end-p)) return 0;
        p += padded;
        if (end-p < 12) return 0;
        uint32_t type = read_le32(p);
        if (type == 0x4000 || type == 0x3000) {
            uint64_t n = read_le64(p+4);
            if (!strcmp(key, "subsystem")) subsystem = n;
            else if (!strcmp(key, "routine")) routine = n;
            else if (!strcmp(key, "type")) domain = n;
            else if (!strcmp(key, "handle")) handle = n;
        } else if (type == 0xa000) {
            if (end-p < 20 || read_le64(p+4) || read_le64(p+12)) return 0;
            p += 20;
            continue;
        } else if (type == 0x9000) {
            uint32_t n = read_le32(p+4);
            size_t padded_size = ((uint64_t)n+3) & ~UINT64_C(3);
            if (!n || padded_size > (size_t)(end-p)-8 ||
                memchr(p+8, 0, n) != p+8+n-1) return 0;
            if (service && !strcmp(key, "name")) *service = (const char *)p+8;
            p += 8+padded_size;
            continue;
        } else if (type == 0xf000) {
            uint32_t bytes = read_le32(p+4);
            if (bytes < 4 || bytes > (size_t)(end-p)-8) return 0;
            if (!strcmp(key, "paths")) paths = read_le32(p+8) != 0;
            p += 8 + (size_t)bytes;
            continue;
        } else return 0;
        p += 12;
    }
    if (p == end && subsystem == 5 && domain == 7 && !handle && routine == 207 &&
        service && *service) return 207;
    if (p != end || subsystem != 3 || domain != 5 || handle != (uint32_t)getpid())
        return 0;
    if ((routine == 800 && paths == 0) || (routine == 802 && paths >= 0) ||
        (routine == 803 && paths == -1)) return (unsigned)routine;
    return 0;
}

static uint32_t ios_notify_service, ios_display_service, ios_render_service;
extern int arm_exec_host_activity_egl_init(void);
extern int arm_exec_host_window_close_requested(void);
extern int arm_exec_fb_width(void);
extern int arm_exec_fb_height(void);
extern unsigned long long luna_comp_frames(void);

static int ios_render_rpc(uint32_t *r)
{
    uint32_t msg = r[0];
    if (r[1] != 3 || r[2] != 24 || msg > UINT32_MAX-60 ||
        !ios_render_service || arm_exec_read32(msg+8) != ios_render_service ||
        arm_exec_read32(msg+12) != r[4] || !ios_port_is(r[4], IOS_REPLY) ||
        arm_exec_read32(msg+20) != 40225) return -1;
    if (r[3] < 60) { r[0] = 0x10004004; return 0; }
    plist_t displays = plist_new_array();
    if (arm_exec_host_activity_egl_init() && !arm_exec_host_window_close_requested()) {
        plist_t panel = plist_new_dict();
        plist_dict_set_item(panel, "kCADisplayName", plist_new_string("LCD"));
        plist_dict_set_item(panel, "kCADisplayDeviceName", plist_new_string("LCD"));
        plist_dict_set_item(panel, "kCADisplayId", plist_new_uint(1));
        plist_dict_set_item(panel, "kCADisplayFrameCount", plist_new_uint(luna_comp_frames()));
        plist_dict_set_item(panel, "kCADisplaySkippedFrameCount", plist_new_uint(0));
        plist_dict_set_item(panel, "kCADisplayClonedFrameCount", plist_new_uint(0));
        plist_dict_set_item(panel, "kCADisplaySkippedClonedFrameCount", plist_new_uint(0));
        plist_array_append_item(displays, panel);
    }
    char *bytes = NULL;
    uint32_t length = 0, address = 0;
    plist_to_bin(displays, &bytes, &length);
    plist_free(displays);
    if (!bytes || !length || arm_exec_a32_image_map(&address, (length+4095)&~4095u, 4095, 1, 3)) {
        plist_mem_free(bytes);
        return -1;
    }
    ios_copyout(address, (const uint8_t *)bytes, length);
    plist_mem_free(bytes);
    uint32_t reply[] = {0x80001200, 52, 0, r[4], 0, 40325,
                        1, address, length, 0x01000100, 0, 1, length, 0, 8};
    for (unsigned i = 0; i < sizeof reply/sizeof *reply; i++)
        arm_exec_write32(msg+4*i, reply[i]);
    r[0] = 0;
    return 0;
}
static int ios_display_rpc(uint32_t *r)
{
    uint32_t msg = r[0];
    if (r[1] != 3 || r[2] != 24 || msg > UINT32_MAX-48 ||
        !ios_display_service || arm_exec_read32(msg+8) != ios_display_service ||
        arm_exec_read32(msg+12) != r[4] || !ios_port_is(r[4], IOS_REPLY)) return -1;
    uint32_t id = arm_exec_read32(msg+20);
    if (id != 6001000 && id != 6001005) return -1;
    uint32_t size = id == 6001000 ? 40 : 52;
    if (r[3] < size+8) { r[0] = 0x10004004; return 0; }
    int alive = arm_exec_host_activity_egl_init() && !arm_exec_host_window_close_requested();
    uint32_t reply[15] = {18u << 8, size, 0, r[4], 0, id+100, 0, 1, 0};
    if (id == 6001000) reply[9] = alive;
    else if (alive) {
        /* GraphicsServices takes physical pixels, Retina scale and the
         * rotation in radians. The host framebuffer is already oriented. */
        float geometry[] = {(float)arm_exec_fb_width(), (float)arm_exec_fb_height(), 2, 0};
        memcpy(reply+9, geometry, sizeof geometry);
    } else {
        size = 36;
        reply[1] = size;
        reply[8] = 5;
    }
    reply[size/4+1] = 8;
    for (unsigned i = 0; i < size/4+2; i++)
        arm_exec_write32(msg+4*i, reply[i]);
    r[0] = 0;
    return 0;
}
static int ios_bootstrap_rpc(uint32_t *r)
{
    uint32_t msg = r[0], size = r[2];
    if ((r[1] & 3) != 3 || size < 44 || msg > UINT32_MAX-size ||
        arm_exec_read32(msg) != 0x131513 || arm_exec_read32(msg+4) != size ||
        !ios_port_is(arm_exec_read32(msg+8), IOS_BOOTSTRAP) ||
        arm_exec_read32(msg+12) != r[4] || !ios_port_is(r[4], IOS_REPLY) ||
        arm_exec_read32(msg+20) != 0x10000000) return -1;
    uint8_t *payload = malloc(size-24);
    if (!payload) return -1;
    ios_copy_from_guest(payload, msg+24, size-24);
    const char *service = NULL;
    unsigned routine = ios_xpc_domain_routine(payload, size-24, &service);
    uint32_t service_port = 0;
    if (routine == 207 && (ios_services || !ios_load_services())) {
        plist_t item = plist_dict_get_item(ios_services, service);
        if (item) {
            uint64_t port = 0;
            plist_get_uint_val(item, &port);
            if (!port) {
                port = ios_port_acquire(IOS_SERVICE);
                plist_set_uint_val(item, port);
            } else if (ios_ports[(port >> 8)-1].send_refs < 65535) {
                ios_ports[(port >> 8)-1].send_refs++;
            }
            service_port = port;
            if (!strcmp(service, "com.apple.CARenderServer")) ios_render_service = port;
            if (!strcmp(service, "com.apple.backboard.display.services")) ios_display_service = port;
            if (!strcmp(service, "com.apple.system.notification_center")) ios_notify_service = port;
        }
    }
    if (routine == 207 && getenv("LUNARIA_TRACE_SVC"))
        fprintf(stderr, "[ios] bootstrap lookup %s port=%#x\n", service, service_port);
    free(payload);
    if (!service_port && routine != 800 && routine != 803) return -1;
    /* Drain the earlier asynchronous image registration before uncorking
     * the domain. Keep the serialized image dictionary for service lookup. */
    while (ios_bootstrap_head) {
        struct ios_bootstrap_message *m = ios_bootstrap_head;
        if (m->id != 0x10000000 || ios_xpc_domain_routine(m->data, m->size, NULL) != 802)
            return -1;
        ios_bootstrap_head = m->next;
        if (!ios_bootstrap_head) ios_bootstrap_tail = &ios_bootstrap_head;
        ios_bootstrap_count--;
        free(ios_domain_images);
        ios_domain_images = m;
    }
    if (routine == 803 && !ios_domain_active) {
        if (!ios_domain_images) return -1;
        ios_domain_active = 1;
    }
    uint32_t reply[24] = {18u << 8, 44, 0, r[4], 0, 0x20000000,
                        0x58504321, 5, 0xf000, 4, 0};
    if (service_port) {
        /* One received send-right descriptor, referenced by the XPC port value. */
        uint32_t message[] = {0x80001200, 0, 0, r[4], 0, 0x20000000,
            1, service_port, 0, 17u << 16, 0x58504321, 5, 0xf000,
            16, 1, 0x74726f70, 0, 0xd000};
        message[1] = sizeof message;
        memcpy(reply, message, sizeof message);
    }
    unsigned reply_size = reply[1];
    unsigned trailer = ((r[1] >> 24) & 15) == 3 ? 52 : 8;
    if (r[3] < reply_size + trailer || msg > UINT32_MAX-reply_size-trailer) {
        r[0] = 0x10004004;
        return 0;
    }
    for (unsigned i = 0; i < reply_size / sizeof *reply; i++)
        arm_exec_write32(msg+i*4, reply[i]);
    for (unsigned i = 0; i < trailer; i+=4)
        arm_exec_write32(msg+reply_size+i, i == 4 ? trailer : 0);
    if (trailer == 52)
        arm_exec_write32(msg+reply_size+40, 1); /* launchd audit token PID */
    r[0] = 0;
    return 0;
}

/* One-way service messages carry the transferred rights until dequeued.
 * Port objects use stable indices even after their last local uref moves. */
static int ios_service_send(uint32_t *r)
{
    uint32_t addr = r[0], size = r[2];
    if (r[1] != 1 || size < 24 || addr > UINT32_MAX-size) return -1;
    uint32_t dest = arm_exec_read32(addr+8), bits = arm_exec_read32(addr);
    if (!ios_port_is(dest, IOS_SERVICE) || (bits & ~0x80000000u) != 19 ||
        arm_exec_read32(addr+12) || arm_exec_read32(addr+16)) return -1;
    struct ios_port *service = &ios_ports[(dest >> 8)-1];
    if (service->queued >= service->queue_limit) return -1;
    uint32_t count = 0;
    if (bits >> 31) {
        if (size < 28) return -1;
        count = arm_exec_read32(addr+24);
        if (count > (size-28)/12) return -1;
    }
    struct ios_queued_message *m = malloc(sizeof *m + (size_t)size);
    if (!m) { r[0] = 0x1000000d; return 0; }
    m->size = size;
    m->next = NULL;
    ios_copy_from_guest(m->bytes, addr, size);
    uint32_t i = 0;
    for (; i < count; i++) {
        uint8_t *d = m->bytes+28+12*i;
        uint32_t name = read_le32(d), disposition = d[10];
        if (d[11] || (disposition != 16 && disposition != 17 &&
            disposition != 19 && disposition != 20)) break;
        if (!name || name == UINT32_MAX) continue;
        uint32_t index = name >> 8;
        if (!index || index > ios_port_count || (name & 255) != 3) break;
        struct ios_port *port = &ios_ports[index-1];
        if (disposition == 16 || disposition == 20) {
            if (!ios_port_is(name, IOS_RECEIVE) && !ios_port_is(name, IOS_REPLY)) break;
            if (disposition == 16) port->receive_transferred = 1;
        } else {
            if (!port->send_refs) break;
            if (disposition == 17) port->send_refs--;
        }
    }
    if (i < count) {
        while (i) {
            uint8_t *d = m->bytes+28+12*--i;
            uint32_t name = read_le32(d);
            if (!name || name == UINT32_MAX) continue;
            struct ios_port *port = &ios_ports[(name >> 8)-1];
            if (d[10] == 16) port->receive_transferred = 0;
            if (d[10] == 17) port->send_refs++;
        }
        free(m);
        return -1;
    }
    if (service->last) service->last->next = m;
    else service->first = m;
    service->last = m;
    service->queued++;
    r[0] = 0;
    return 0;
}

struct ios_notify_registration {
    struct ios_notify_registration *next;
    uint32_t token, slot, delivery_port;
    uint64_t name_id;
    char name[];
};
static struct ios_notify_registration *ios_notify_clients;
static uint32_t ios_notify_slots[1024], ios_notify_last_slot;
static uint64_t ios_notify_next_name_id;
static int ios_notify_shm_fd = -1;

#ifdef __linux__
static int ios_notify_shm_open(uint32_t *r)
{
    char name[1024];
    int error = ios_guest_path(r[0], name);
    if (error) return error;
    if (strcmp(name, "apple.shm.notification_center")) return -2;
    if ((r[1] & 3) != O_RDONLY) return -13;
    if (ios_notify_shm_fd < 0) {
        int fd = memfd_create(name, MFD_CLOEXEC);
        if (fd < 0) return -errno;
        ios_notify_slots[0] = ios_notify_pid();
        if (write(fd, ios_notify_slots, sizeof ios_notify_slots) != sizeof ios_notify_slots) {
            close(fd);
            return -5;
        }
        ios_notify_shm_fd = fd;
    }
    char path[48];
    snprintf(path, sizeof path, "/proc/self/fd/%d", ios_notify_shm_fd);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    return fd < 0 ? -errno : ios_install_fd(fd, 1);
}
#endif


static int ios_notify_rpc(uint32_t *r)
{
    uint32_t msg = r[0];
    if (r[2] < 24 || msg > UINT32_MAX-68 || !ios_notify_service ||
        arm_exec_read32(msg+8) != ios_notify_service) return -1;
    uint32_t id = arm_exec_read32(msg+20);
    int deliver = id == 78945698 && r[2] == 68 && r[1] == 1 &&
                  !arm_exec_read32(msg+12);
    if (!deliver && (r[1] != 3 || !ios_port_is(r[4], IOS_REPLY) ||
        arm_exec_read32(msg+12) != r[4])) return -1;
    if ((id == 78945679 || id == 78945681) && r[2] == 36) {
        uint32_t token = arm_exec_read32(msg+32);
        struct ios_notify_registration **link = &ios_notify_clients;
        while (*link && (*link)->token != token) link = &(*link)->next;
        uint32_t status = *link ? 0 : 2; /* NOTIFY_STATUS_INVALID_TOKEN */
        uint32_t size = id == 78945681 ? 48 : 40;
        if (r[3] < size+8) { r[0] = 0x10004004; return 0; }
        uint32_t reply[] = {18u << 8, size, 0, r[4], 0, id+100, 0, 1, 0, 0, 0, 0, 0, 8};
        if (id == 78945681) {
            if (*link && !strcmp((*link)->name, "com.apple.system.notify.ipc_version")) {
                reply[9] = 2; /* notifyd IPC protocol */
                reply[10] = ios_notify_pid(); /* guest notifyd PID */
            }
        } else if (*link) {
            struct ios_notify_registration *reg = *link;
            *link = reg->next;
            free(reg);
        }
        reply[size/4-1] = status;
        reply[size/4] = 0;
        reply[size/4+1] = 8;
        for (unsigned i = 0; i < size/4+2; i++) arm_exec_write32(msg+4*i, reply[i]);
        r[0] = 0;
        return 0;
    }
    int check = id == 78945695 && r[2] == 56;
    if ((!deliver && !check && (id != 78945669 || r[2] != 52)) || arm_exec_read32(msg+24) != (deliver ? 2u : 1u) ||
        arm_exec_read32(msg+36) != 0x01000100) return -1;
    uint32_t name = arm_exec_read32(msg+28), len = arm_exec_read32(msg+32);
    uint32_t extra = deliver ? 12 : 0, delivery_port = 0;
    if (deliver) {
        delivery_port = arm_exec_read32(msg+40);
        if (arm_exec_read32(msg+48) != (17u << 16) ||
            !ios_port_is(delivery_port, IOS_RECEIVE) ||
            !ios_ports[(delivery_port >> 8)-1].send_refs) return -1;
    }
    if (!len || len != arm_exec_read32(msg+48+extra) || !name || name > UINT32_MAX-len ||
        (uint64_t)len + sizeof(struct ios_notify_registration)+1 > SIZE_MAX) return -1;
    if (!deliver && r[3] < (check ? 64u : 52u)) { r[0] = 0x10004004; return 0; }
    struct ios_notify_registration *reg = malloc(sizeof *reg + (size_t)len + 1);
    if (!reg) return -1;
    ios_copy_from_guest((uint8_t *)reg->name, name, len);
    reg->name[len] = 0;
    reg->delivery_port = delivery_port;
    reg->token = (check || deliver) ? arm_exec_read32(msg+52+extra) : (ios_notify_clients ? ios_notify_clients->token+1 : 1);
    if (check || deliver) {
        struct ios_notify_registration **link = &ios_notify_clients;
        while (*link && (*link)->token != reg->token) link = &(*link)->next;
        if (*link) {
            struct ios_notify_registration *old = *link;
            *link = old->next;
            free(old);
        }
    }
    reg->slot = 0;
    reg->name_id = 0;
    for (struct ios_notify_registration *c = ios_notify_clients; c; c = c->next) {
        if (!strcmp(c->name, reg->name)) {
            reg->name_id = c->name_id;
            if (c->slot) reg->slot = c->slot;
        }
    }
    if (!reg->name_id) reg->name_id = ++ios_notify_next_name_id;
    if (check && !reg->slot) {
        for (unsigned i = 0; i < 1023; i++) {
            ios_notify_last_slot = ios_notify_last_slot % 1023 + 1;
            int occupied = 0;
            for (struct ios_notify_registration *c = ios_notify_clients; c; c = c->next)
                if (c->slot == ios_notify_last_slot) { occupied = 1; break; }
            if (!occupied) break;
        }
        reg->slot = ios_notify_last_slot;
        ios_notify_slots[reg->slot] = 1;
        if (ios_notify_shm_fd >= 0 &&
            pwrite(ios_notify_shm_fd, &ios_notify_slots[reg->slot], 4, reg->slot*4) != 4) {
            free(reg);
            return -1;
        }
    }
    reg->next = ios_notify_clients;
    ios_notify_clients = reg;
    if (deliver) {
        ios_ports[(delivery_port >> 8)-1].send_refs--;
        r[0] = 0;
        return 0;
    }
    uint32_t size = check ? 56 : 44;
    uint32_t reply[] = {18u << 8, size, 0, r[4], 0, id+100, 0, 1, 0,
                        reg->token, 0, 0, 0, 0, 0, 8};
    if (check) {
        reply[9] = sizeof ios_notify_slots;
        reply[10] = reg->slot;
        reply[11] = (uint32_t)reg->name_id;
        reply[12] = reg->name_id >> 32;
    }
    reply[size/4+1] = 8;
    for (unsigned i = 0; i < size/4+2; i++) arm_exec_write32(msg+4*i, reply[i]);
    r[0] = 0;
    return 0;
}

static int ios_bootstrap_send(uint32_t *r)
{
    uint32_t msg = r[0];
    if (r[1] != 1 || r[2] != 40 || msg > UINT32_MAX - 39 ||
        arm_exec_read32(msg) != 0x80130013 || arm_exec_read32(msg+12) ||
        !ios_port_is(arm_exec_read32(msg+8), IOS_BOOTSTRAP) ||
        arm_exec_read32(msg+24) != 1 || ios_bootstrap_count >= 5)
        return -1;
    uint32_t desc = arm_exec_read32(msg+36), addr = arm_exec_read32(msg+28);
    uint32_t size = arm_exec_read32(msg+32), voucher = arm_exec_read32(msg+16);
    if ((desc & ~1u) != 0x01000100 || !ios_port_is(voucher, IOS_DEFAULT_BANK_VOUCHER))
        return -1;
    uint64_t end = (uint64_t)addr + size;
    if (end > UINT64_C(1) << 32) { r[0] = 0x1000000c; return 0; }
    for (uint64_t at = addr; at < end;) {
        uint32_t base, length, prot;
        uint64_t offset;
        if (!arm_exec_a32_image_region(at, &base, &length, &prot, &offset) ||
            !(prot & 1) || base > at || (uint64_t)base + length <= at) {
            r[0] = 0x1000000c; /* MACH_SEND_INVALID_MEMORY */
            return 0;
        }
        at = (uint64_t)base + length;
    }
    struct ios_bootstrap_message *m = malloc(sizeof *m + (size_t)size);
    if (!m) { r[0] = 0x1000000d; return 0; }
    m->next = NULL;
    m->id = arm_exec_read32(msg+20);
    m->size = size;
    m->voucher = voucher; /* The queued message retains the voucher object. */
    ios_copy_from_guest(m->data, addr, size);
    *ios_bootstrap_tail = m;
    ios_bootstrap_tail = &m->next;
    ios_bootstrap_count++;
    if ((desc & 1) && size)
        arm_exec_a32_image_deallocate(addr & ~4095u, (end + 4095) & ~UINT64_C(4095));
    r[0] = 0;
    return 0;
}

static int ios_madvise(uint32_t addr, uint32_t length, uint32_t advice)
{
    if (advice > 5) return 22;
    uint64_t end = (uint64_t)addr + length;
    if (end > (UINT64_C(1) << 32)) return 22;
    uint64_t cursor = addr & ~4095u;
    end = (end + 4095) & ~UINT64_C(4095);
    while (cursor < end) {
        uint32_t base, size, prot;
        uint64_t offset;
        if (!arm_exec_a32_image_region((uint32_t)cursor, &base, &size, &prot, &offset))
            return 22;
        cursor = (uint64_t)base + size;
    }
    return 0;
}

static int ios_short_bsdinfo(const uint32_t *r)
{
    uint32_t pid = (uint32_t)getpid();
    if (r[1] != pid) return -3;
    if (r[6] < 64) return -12;
    if (!r[5] || r[5] > UINT32_MAX-63) return -14;
    uint32_t fields[16] = {pid, 1, pid, 2}; /* SRUN, launchd child */
    for (unsigned i = 9; i <= 14; i++) fields[i] = 501;
    for (unsigned i = 0; i < 16; i++) arm_exec_write32(r[5]+4*i, fields[i]);
    ios_copyout(r[5]+16, (const uint8_t *)ios_proc_comm, sizeof ios_proc_comm);
    return 64;
}

static int ios_process_identifier(const uint32_t *r)
{
    if (r[1] != (uint32_t)getpid()) return -3;
    if (r[6] < 56) return -12;
    if (!r[5] || r[5] > UINT32_MAX-55) return -14;
    ios_copyout(r[5], ios_main_uuid, sizeof ios_main_uuid);
    arm_exec_write32(r[5]+16, (uint32_t)ios_process_uniqueid);
    arm_exec_write32(r[5]+20, (uint32_t)(ios_process_uniqueid >> 32));
    arm_exec_write32(r[5]+24, 1);
    for (unsigned off = 28; off < 56; off += 4) arm_exec_write32(r[5]+off, 0);
    return 56;
}

static int ios_region_pathinfo(const uint32_t *r)
{
    enum { path_offset = 248, reply_size = path_offset + 1024 };
    if (r[1] != (uint32_t)getpid()) return -3;
    if (r[6] < reply_size) return -12;
    if (!r[5] || r[5] > UINT32_MAX - (reply_size - 1)) return -14;
    uint32_t base, size, prot;
    uint64_t offset;
    const char *path = r[4] ? NULL :
        arm_exec_a32_image_region(r[3], &base, &size, &prot, &offset);
    if (!path || path[0] != '/') return -22;
    size_t length = strlen(path) + 1;
    if (length > 1024) return -63;
    int fd = ios_root_open(path, O_RDONLY);
    if (fd < 0) return -errno;
    struct stat st;
    int error = fstat(fd, &st) < 0 ? -errno : 0;
    close(fd);
    if (error) return error;
    uint32_t words[reply_size / 4] = {
        [0] = prot, [1] = prot, [2] = 1, [3] = 2,
        [4] = offset, [5] = offset >> 32,
        [20] = base, [22] = size,
        [24] = st.st_dev, [25] = (uint16_t)st.st_mode | ((uint32_t)(uint16_t)st.st_nlink << 16),
        [26] = st.st_ino, [27] = (uint64_t)st.st_ino >> 32, [28] = st.st_uid, [29] = st.st_gid,
        [30] = st.st_atim.tv_sec, [32] = st.st_atim.tv_nsec,
        [34] = st.st_mtim.tv_sec, [36] = st.st_mtim.tv_nsec,
        [38] = st.st_ctim.tv_sec, [40] = st.st_ctim.tv_nsec,
        [46] = st.st_size, [47] = (uint64_t)st.st_size >> 32,
        [48] = st.st_blocks, [49] = (uint64_t)st.st_blocks >> 32, [50] = st.st_blksize,
        [53] = st.st_rdev, [58] = 1 /* VREG */
    };
    for (size_t i = 0; i < reply_size/4; i++) arm_exec_write32(r[5] + 4*i, words[i]);
    ios_copyout(r[5] + path_offset, (const uint8_t *)path, length);
    return reply_size;
}

static int ios_getattrlist(const uint32_t *r)
{
    char path[1024];
    int error = ios_guest_path(r[0], path);
    if (error) return error;
    if (!r[1] || r[1] > UINT32_MAX - 23 || !r[2]) return -14;
    if (arm_exec_read32(r[1]) != 5) return -22;
    uint32_t attrs = arm_exec_read32(r[1]+4);
    if (attrs & ~0x2bu || r[4] & ~1u) return -22;
    for (unsigned i = 2; i < 6; i++) if (arm_exec_read32(r[1]+i*4)) return -22;
#ifdef __linux__
    int fd = ios_root_open(path, O_PATH | ((r[4] & 1) ? O_NOFOLLOW : 0));
#else
    int fd = ios_root_open(path, O_RDONLY);
#endif
    if (fd < 0) return -errno;
    struct stat st;
    error = fstat(fd, &st) < 0 ? -errno : 0;
    close(fd);
    if (error) return error;
    uint32_t words[263] = {0};
    unsigned used = 1;
    if (attrs & 1) used += 2;
    if (attrs & 2) words[used++] = st.st_dev;
    if (attrs & 8) {
        unsigned kind = (st.st_mode >> 12) & 15;
        static const uint8_t vnode_types[16] = {[1]=7, [2]=4, [4]=2, [6]=3, [8]=1, [10]=5, [12]=6};
        words[used++] = vnode_types[kind];
    }
    if (attrs & 32) { words[used++] = st.st_ino; words[used++] = 0; }
    if (attrs & 1) {
        size_t end = strlen(path);
        while (end > 1 && path[end-1] == '/') path[--end] = 0;
        char *name = strrchr(path, '/');
        if (!name) name = path;
        else if (name[1]) name++;
        size_t len = strlen(name)+1;
        words[1] = (used-1)*4;
        words[2] = len;
        memcpy(words+used, name, len);
        used += (len+3)/4;
    }
    unsigned bytes = used*4;
    if (bytes > r[3]) bytes = r[3];
    words[0] = bytes;
    if (bytes && r[2] > UINT32_MAX - (bytes-1)) return -14;
    ios_copyout(r[2], (const uint8_t *)words, bytes);
    return 0;
}

static int ios_svc(uint32_t immediate, uint32_t *regs, uint32_t *cpsr)
{
    static int trace = -1;
    if (trace < 0) trace = getenv("LUNARIA_TRACE_SVC") != NULL;
    if (trace) fprintf(stderr, "[ios] svc %d pc=%#x args=%#x,%#x,%#x,%#x,%#x,%#x,%#x,%#x\n",
        (int32_t)regs[12], regs[15], regs[0], regs[1], regs[2], regs[3],
        regs[4], regs[5], regs[6], regs[8]);
    if (immediate >= IOS_HOST_SVC) return ios_host_svc(immediate, regs);
    if (immediate == 0x80) {
        switch ((int32_t)regs[12]) {
        case 0: { /* indirect BSD syscall, r0 contains its number */
            if (!regs[0] || regs[0] > INT32_MAX) break;
            uint32_t args[16];
            memcpy(args, regs, sizeof args);
            args[12] = regs[0];
            for (unsigned i = 0; i < 6; i++) args[i] = regs[i+1];
            int result = ios_svc(immediate, args, cpsr);
            regs[0] = args[0];
            regs[1] = args[1];
            return result;
        }
        case 294: /* shared_region_check_np */
            if (!ios_shared_region) regs[0] = 12;
            else if (!regs[0] || regs[0] > UINT32_MAX - 7) regs[0] = 14;
            else {
                arm_exec_write32(regs[0], ios_shared_region);
                arm_exec_write32(regs[0]+4, 0);
                regs[0] = 0;
            }
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(regs[0] != 0) << 29);
            return 0;
        case -3: { /* ARM mach_absolute_time fast trap */
            struct timespec now;
            if (clock_gettime(CLOCK_MONOTONIC, &now)) return -1;
            uint64_t ticks = (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
            regs[0] = (uint32_t)ticks;
            regs[1] = (uint32_t)(ticks >> 32);
            return 0;
        }
        case -91: { /* mk_timer_create returns the timer receive right */
            uint32_t name = ios_port_acquire(IOS_RECEIVE);
            if (name) {
                struct ios_port *port = &ios_ports[(name >> 8)-1];
                port->timer = 1;
                port->send_refs = 0;
                port->queue_limit = 5;
            }
            regs[0] = name;
            return 0;
        }
        case -89: /* mach_timebase_info: absolute ticks are nanoseconds */
            if (!regs[0] || regs[0] > UINT32_MAX - 7) regs[0] = 1;
            else {
                arm_exec_write32(regs[0], 1);
                arm_exec_write32(regs[0]+4, 1);
                regs[0] = 0;
            }
            return 0;
        case INT32_MIN: /* ARM platform syscall, r3 selects the operation */
            if (regs[3] != 2) break;
            arm_exec_a32_set_thread_pointer(regs[0] & ~3u);
            regs[0] = 0;
            return 0;
        case 92: { /* fcntl */
            int result;
            uint32_t fd = regs[0];
            if (fd >= ios_nofile_default || !ios_fds[fd]) result = -9;
            else if (regs[1] == 1) result = ios_fd_cloexec[fd];
            else if (regs[1] == 2) {
                ios_fd_cloexec[fd] = regs[2] & 1;
                result = 0;
            }
#ifdef __linux__
            else if (regs[1] == 50) result = ios_getpath(regs);
#endif
            else break;
            regs[0] = result < 0 ? -result : result;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(result < 0) << 29);
            return 0;
        }
        case 116: { /* gettimeofday, ARMv7 user32_timeval */
            struct timespec wall, monotonic;
            uint32_t tv = regs[0], tz = regs[1], absolute = regs[2];
            if (tv > UINT32_MAX-7 || tz > UINT32_MAX-7 || absolute > UINT32_MAX-7) {
                regs[0] = 14;
                *cpsr |= 1u << 29;
                return 0;
            }
            if (tv && clock_gettime(CLOCK_REALTIME, &wall)) return -1;
            if (absolute && clock_gettime(CLOCK_MONOTONIC, &monotonic)) return -1;
            if (tv) {
                arm_exec_write32(tv, (uint32_t)wall.tv_sec);
                arm_exec_write32(tv+4, (uint32_t)(wall.tv_nsec / 1000));
            }
            if (tz) {
                arm_exec_write32(tz, 0);
                arm_exec_write32(tz+4, 0);
            }
            if (absolute) {
                uint64_t ticks = (uint64_t)monotonic.tv_sec * 1000000000 + monotonic.tv_nsec;
                arm_exec_write32(absolute, (uint32_t)ticks);
                arm_exec_write32(absolute+4, (uint32_t)(ticks >> 32));
            }
            regs[0] = 0;
            *cpsr &= ~(1u << 29);
            return 0;
        }
        case 194: { /* getrlimit */
            if ((regs[0] & ~0x1000u) != 8) break;
            uint32_t out = regs[1];
            if (!out || out > UINT32_MAX - 15) {
                regs[0] = 14;
                *cpsr |= 1u << 29;
            } else {
                arm_exec_write32(out, ios_nofile_default);
                arm_exec_write32(out + 4, 0);
                arm_exec_write32(out + 8, UINT32_MAX);
                arm_exec_write32(out + 12, INT32_MAX);
                regs[0] = 0;
                *cpsr &= ~(1u << 29);
            }
            return 0;
        }
        case 33: { /* access: real uid and gid of the app process */
            char path[1024];
            int error = ios_guest_path(regs[0], path);
            if (regs[1] & ~7u) error = -22;
            if (!error) {
#ifdef __linux__
                int fd = ios_root_open(path, O_PATH);
#else
                int fd = ios_root_open(path, O_RDONLY);
#endif
                if (fd < 0) error = -errno;
                else {
                    struct stat st;
                    if (fstat(fd, &st)) error = -errno;
                    else {
                        unsigned shift = st.st_uid == 501 ? 6 : st.st_gid == 501 ? 3 : 0;
                        if ((regs[1] & (st.st_mode >> shift)) != regs[1]) error = -13;
                    }
                    close(fd);
                }
            }
            regs[0] = (uint32_t)-error;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(error != 0) << 29);
            return 0;
        }
        case 24: /* getuid */
        case 25: /* geteuid */
        case 43: /* getegid */
        case 47: /* getgid */
            regs[0] = 501; /* iOS mobile account for app processes */
            *cpsr &= ~(1u << 29);
            return 0;
        case 20: /* getpid */
            regs[0] = (uint32_t)getpid();
            *cpsr &= ~(1u << 29);
            return 0;
#ifdef __linux__
        case 98: {
            int result = ios_local_connect(regs);
            regs[0] = -result;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(result < 0) << 29);
            return 0;
        }
#endif
        case 97: { /* socket(AF_LOCAL) */
            if (regs[0] != 1) break;
            int type;
            switch (regs[1]) {
            case 1: type = SOCK_STREAM; break;
            case 2: type = SOCK_DGRAM; break;
            case 5: type = SOCK_SEQPACKET; break;
            default: regs[0] = 44; *cpsr |= 1u << 29; return 0;
            }
            int fd = socket(AF_UNIX, type | SOCK_CLOEXEC, regs[2]);
            int result = fd >= 0 ? ios_install_fd(fd, 0) :
                         errno == EPROTONOSUPPORT ? -43 : -errno;
            regs[0] = result < 0 ? -result : result;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(result < 0) << 29);
            return 0;
        }
        case 331: { /* __disable_threadsignal: permanent for this uthread */
            uint32_t name = ios_current_thread_port(0);
            if (!name) { regs[0] = 12; *cpsr |= 1u << 29; return 0; }
            struct ios_port *thread = &ios_ports[(name >> 8)-1];
            thread->signals_disabled = 1;
            thread->cancellation_disabled = 1;
            regs[0] = 0;
            *cpsr &= ~(1u << 29);
            return 0;
        }
        case 327: /* IPA launch does not perform a set-ID exec or credential change. */
            regs[0] = 0;
            *cpsr &= ~(1u << 29);
            return 0;
        case 169: /* csops(pid, CS_OPS_STATUS, flags, size) */
            if (regs[1] != 0 && regs[1] != 7) break;
            if (regs[0] && regs[0] != (uint32_t)getpid()) regs[0] = 3;
            else if (regs[1] == 7) regs[0] = 22; /* CS_VALID and CS_DEBUGGED are clear */
            else if (regs[2] > UINT32_MAX - 3) regs[0] = 14;
            else {
                /* The standalone image loader has not established a trust chain
                 * or enabled kernel signature enforcement for this process. */
                if (regs[2]) arm_exec_write32(regs[2], 0);
                regs[0] = 0;
            }
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(regs[0] != 0) << 29);
            return 0;
#ifdef __linux__
        case 58: { /* readlink */
            char path[1024], target[1024];
            int result = ios_guest_path(regs[0], path);
            size_t cap = regs[2] < sizeof target ? regs[2] : sizeof target;
            if (!result && (!regs[1] || (cap && regs[1] > UINT32_MAX - (cap-1)))) result = -14;
            if (!result) {
                int fd = ios_root_open(path, O_PATH | O_NOFOLLOW);
                if (fd < 0) result = -errno;
                else {
                    ssize_t n = readlinkat(fd, "", target, cap);
                    result = n < 0 ? -(errno == ENOENT ? EINVAL : errno) : (int)n;
                    if (n > 0) ios_copyout(regs[1], (uint8_t *)target, n);
                    close(fd);
                }
            }
            regs[0] = result < 0 ? -result : result;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(result < 0) << 29);
            return 0;
        }
#endif
#ifdef __linux__
        case 266: {
            int result = ios_notify_shm_open(regs);
            regs[0] = result < 0 ? -result : result;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(result < 0) << 29);
            return 0;
        }
#endif
        case 197: { /* mmap: anonymous private mapping */
            uint32_t address = regs[0], length = regs[1], prot = regs[2];
#ifdef __linux__
            if (regs[3] == 1 && ios_notify_shm_fd >= 0) {
                uint32_t slot = regs[4], error = 0;
                struct stat requested, object;
                uint64_t offset = regs[5] | (uint64_t)regs[6] << 32;
                if (slot >= ios_nofile_default || !ios_fds[slot]) error = 9;
                else if (fstat(ios_fds[slot]-1, &requested) || fstat(ios_notify_shm_fd, &object) ||
                         requested.st_dev != object.st_dev || requested.st_ino != object.st_ino) break;
                else if (prot & ~1u) error = 13;
                else if (!length || length > sizeof ios_notify_slots || offset) error = 22;
                else if (arm_exec_a32_image_map(&address, 4096, 4095, 1, prot)) error = 12;
                else if ((error = arm_exec_a32_image_share(address, 4096, ios_notify_shm_fd, offset)))
                    arm_exec_a32_image_deallocate(address, (uint64_t)address+4096);
                regs[0] = error ? error : address;
                *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(error != 0) << 29);
                return 0;
            }
#endif
            if (regs[3] != 0x1002) break;
            uint32_t error = 0;
            if (!length || length > UINT32_MAX - 4095 || (prot & ~7u))
                error = 22;
            else if (arm_exec_a32_image_map(&address, (length + 4095) & ~4095u,
                                            4095, 1, prot))
                error = 12;
            regs[0] = error ? error : address;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(error != 0) << 29);
            return 0;
        }
        case 74: { /* mprotect */
            uint32_t prot = regs[2] & 7u;
            if (prot & 6) prot |= 1;
            regs[0] = arm_exec_a32_image_protect(regs[0], regs[1], prot);
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(regs[0] != 0) << 29);
            return 0;
        }
        case 381: { /* sandbox_container_path_for_pid */
            char policy[1024];
            uint32_t args = regs[2], error = 0;
            if (regs[1] != 4 || ios_guest_path(regs[0], policy) || strcmp(policy, "Sandbox")) break;
            if (!args || args > UINT32_MAX - 23) error = 14;
            else {
                uint32_t out = arm_exec_read32(args+8);
                size_t len = strlen(ios_container_path)+1;
                uint64_t capacity = arm_exec_read32(args+16) | ((uint64_t)arm_exec_read32(args+20)<<32);
                if (arm_exec_read32(args) != (uint32_t)getpid() || arm_exec_read32(args+4)) error = 3;
                else if (!ios_container_path[0]) error = 2;
                else if (!out || arm_exec_read32(args+12) || out > UINT32_MAX - (len-1)) error = 14;
                else if (capacity < len) error = 34;
                else ios_copyout(out, (const uint8_t *)ios_container_path, len);
            }
            regs[0] = error;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(error != 0) << 29);
            return 0;
        }
        case 75:
            regs[0] = ios_madvise(regs[0], regs[1], regs[2]);
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(regs[0] != 0) << 29);
            return 0;
        case 220: {
            int result = ios_getattrlist(regs);
            regs[0] = -result;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(result < 0) << 29);
            return 0;
        }
        case 336: /* proc_info(PROC_INFO_CALL_PIDINFO, PROC_PIDREGIONPATHINFO) */
            if (regs[0] != 2 || (regs[2] != 8 && regs[2] != 13 && regs[2] != 17)) break;
            {
                int result;
                if (regs[2] == 17) result = ios_process_identifier(regs);
                else if (regs[2] == 13) result = ios_short_bsdinfo(regs);
                else result = ios_region_pathinfo(regs);
                regs[0] = result < 0 ? -result : result;
                *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(result < 0) << 29);
                return 0;
            }
        case 121: case 412: {
            int result = ios_writev(regs);
            regs[0] = result < 0 ? -result : result;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(result < 0) << 29);
            return 0;
        }
        case 199: { /* lseek, 64-bit offset and return value */
            uint32_t slot = regs[0];
            int error = 0;
            int64_t offset = (int64_t)(int32_t)regs[2] * INT64_C(4294967296) + regs[1];
            off_t position = 0;
            if (slot >= ios_nofile_default || !ios_fds[slot]) error = 9;
            else if (regs[3] > 2) error = 22;
            else if ((position = lseek(ios_fds[slot]-1, offset, regs[3])) < 0)
                error = errno == EOVERFLOW ? 84 : errno;
            regs[0] = error ? (uint32_t)error : (uint32_t)position;
            regs[1] = error ? 0 : (uint64_t)position >> 32;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(error != 0) << 29);
            return 0;
        }
        case 463: case 464: { /* openat, openat_nocancel */
            if ((int32_t)regs[0] != -2 && (arm_exec_read32(regs[1]) & 255) != '/') break;
            int result = ios_device_open(regs[1], regs[2]);
            regs[0] = result < 0 ? -result : result;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(result < 0) << 29);
            return 0;
        }
        case 338: case 339:
        case 5: case 398:
        case 153: case 414:
        case 3: case 396:
        case 6: case 399: {
            uint32_t call = regs[12];
            int result = (call == 338 || call == 339) ? ios_stat64(regs) : (call == 5 || call == 398) ? ios_device_open(regs[0], regs[1])
                         : ios_device_io(regs, call == 6 || call == 399);
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(result < 0) << 29);
            regs[0] = result < 0 ? -result : result;
            return 0;
        }
        case 500: {
            uint8_t data[256];
            uint32_t address = regs[0], n = regs[1], error = 0;
            if (n > sizeof data) error = 5;
            else if (n && (!address || n - 1 > UINT32_MAX - address)) error = 14;
            else if (getentropy(data, n)) error = 5;
            else ios_copyout(address, data, n);
            regs[0] = error;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(error != 0) << 29);
            return 0;
        }
        case 360: { /* bsdthread_create */
            uint32_t stack = regs[2], self = regs[3], flags = regs[4];
            uint32_t allocation = 0, extent = 0, error = 0;
            if (!ios_pthread.registered) error = 22;
            else if (!(flags & 0x01000000)) {
                uint64_t bytes = (uint64_t)stack + ios_pthread.size + 4096;
                if (bytes > UINT32_MAX-4095) error = 12;
                else {
                    extent = ((uint32_t)bytes + 4095) & ~4095u;
                    if (arm_exec_a32_image_map(&allocation, extent, 4095, 1, 3)) error = 12;
                    else if (arm_exec_a32_image_protect(allocation, 4096, 0)) error = 12;
                    self = allocation + 4096 + stack;
                }
            }
            uint32_t port = error ? 0 : ios_port_acquire(IOS_THREAD);
            if (!error && !port) error = 12;
            if (!error) {
                uint32_t tls = ios_pthread.tsd_offset ? self + ios_pthread.tsd_offset : 0;
                uint32_t args[] = {self, port, regs[0], regs[1], stack,
                                   flags | (tls ? 0x10000000 : 0)};
                uint32_t sp = (flags & 0x01000000) ? stack : self;
                int tid = arm_exec_a32_image_thread(ios_pthread.start, sp-16, args, tls);
                if (tid < 0) error = 35;
                else ios_ports[(port >> 8)-1].thread_id = (uint32_t)tid;
            }
            if (error && allocation) arm_exec_a32_image_deallocate(allocation, (uint64_t)allocation+extent);
            if (error && port) ios_ports[(port >> 8)-1].send_refs = 0;
            regs[0] = error ? error : self;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(error != 0) << 29);
            return 0;
        }
        case 366: { /* bsdthread_register returns supported pthread features */
            uint32_t error = ios_register_threads(regs);
            regs[0] = error ? error : 0x41; /* dispatch callbacks and kevent workqueue ABI */
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(error != 0) << 29);
            return 0;
        }
        case 367: /* workq_open is idempotent after bsdthread_register */
        case 368: { /* workq_kernreturn */
            uint32_t error = 0;
            if (!ios_pthread.registered) error = 22;
            else if (regs[12] == 367) ios_pthread.workqueue_open = 1;
            else if (regs[0] == 0x10) {
                ios_pthread.serialno_offset = regs[2];
                ios_pthread.kevent_delivery = regs[3] & 1;
            } else break;
            regs[0] = error;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(error != 0) << 29);
            return 0;
        }
        case 374: {
            int result;
            if (ios_workq_kevent(regs, &result)) {
                if (regs[2] && regs[1] && regs[1] <= UINT32_MAX-72)
                    fprintf(stderr, "[ios] kevent ident=%#x filter=%d flags=%#x fflags=%#x options=%#x\n",
                            arm_exec_read32(regs[1]), (int16_t)arm_exec_read32(regs[1]+8),
                            arm_exec_read32(regs[1]+8)>>16, arm_exec_read32(regs[1]+24),
                            arm_exec_read32(regs[13]+28));
                break;
            }
            regs[0] = result < 0 ? -result : result;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(result < 0) << 29);
            return 0;
        }
        case 372: { /* thread_selfid, 64-bit result in r0:r1 */
            uint64_t thread_id = 1; /* main thread */
            uint32_t tid = arm_exec_a32_image_tid();
            if (tid) {
                for (uint32_t i = ios_port_count; i > 0; i--) {
                    if (ios_ports[i-1].kind == IOS_THREAD && ios_ports[i-1].thread_id == tid) {
                        thread_id = (uint64_t)i + 1;
                        break;
                    }
                }
            }
            regs[0] = (uint32_t)thread_id;
            regs[1] = (uint32_t)(thread_id >> 32);
            *cpsr &= ~(1u << 29);
            return 0;
        }
        case 202:
            if (regs[0] > UINT32_MAX-15 || arm_exec_read32(regs[0]) != 1) break;
            if (regs[1] == 4) {
                if (arm_exec_read32(regs[0]+4) != 14 || arm_exec_read32(regs[0]+8) != 1) break;
            } else if (regs[1] != 2 || (arm_exec_read32(regs[0]+4) != 35 &&
                                         arm_exec_read32(regs[0]+4) != 65)) break;
            regs[0] = ios_sysctl_kernel(regs, arm_exec_read32(regs[0]+4));
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(regs[0] != 0) << 29);
            return 0;
        case -31:
            if (trace && (regs[1] & 1) && regs[2] >= 24)
                fprintf(stderr, "[ios] send id=%u dest=%#x\n", arm_exec_read32(regs[0]+20), arm_exec_read32(regs[0]+8));
            if ((regs[1] & 1) && regs[2] >= 24 && regs[0] <= UINT32_MAX-23 &&
                !arm_exec_read32(regs[0]+8)) {
                regs[0] = 0x10000003; /* MACH_SEND_INVALID_DEST */
                return 0;
            }
            /* Poll of a guest-owned receive right with an empty message queue. */
            if ((regs[1] & 0x103u) == 0x102 && !regs[5] &&
                ios_port_is(regs[4], IOS_RECEIVE)) {
                regs[0] = 0x10004003; /* MACH_RCV_TIMED_OUT */
                return 0;
            }
            if (!ios_bootstrap_rpc(regs) || !ios_bootstrap_send(regs) || !ios_notify_rpc(regs) || !ios_display_rpc(regs) || !ios_render_rpc(regs) || !ios_service_send(regs) || !ios_host_rpc(regs))
                return 0;
            break;
        case -21: { /* mach_port_insert_right, MAKE_SEND on a receive right */
            if (regs[3] != 20) break;
            uint32_t name = regs[2];
            if (!ios_port_is(regs[0], IOS_TASK)) regs[0] = 4;
            else if (!ios_port_is(name, IOS_RECEIVE)) regs[0] = 17;
            else if (regs[1] != name) regs[0] = 21; /* KERN_RIGHT_EXISTS */
            else {
                struct ios_port *port = &ios_ports[(name >> 8)-1];
                if (port->send_refs < 65535) port->send_refs++;
                regs[0] = 0;
            }
            return 0;
        }
        case -19: { /* mach_port_mod_refs, send rights */
            if (regs[2] != 0) break;
            uint32_t name = regs[1], index = name >> 8;
            if (!ios_port_is(regs[0], IOS_TASK)) regs[0] = 4;
            else if ((name & 255) != 3 || !index || index > ios_port_count) regs[0] = 15;
            else {
                struct ios_port *port = &ios_ports[index-1];
                int64_t refs = (int64_t)port->send_refs + (int32_t)regs[3];
                if (!port->send_refs) regs[0] = (port->kind == IOS_REPLY || port->kind == IOS_RECEIVE) ? 17 : 15;
                else if (refs < 0) regs[0] = 19;
                else if (refs > 65535) regs[0] = 19;
                else { port->send_refs = (uint32_t)refs; regs[0] = 0; }
            }
            return 0;
        }
        case -18: { /* mach_port_deallocate: release one send uref */
            uint32_t name = regs[1], index = name >> 8;
            if (!ios_port_is(regs[0], IOS_TASK)) regs[0] = 4;
            else if (!name || name == UINT32_MAX) regs[0] = 0;
            else if ((name & 255) != 3 || !index || index > ios_port_count ||
                     (!ios_ports[index-1].send_refs && ios_ports[index-1].kind != IOS_REPLY && ios_ports[index-1].kind != IOS_RECEIVE))
                regs[0] = 15; /* KERN_INVALID_NAME */
            else if (!ios_ports[index-1].send_refs) regs[0] = 17;
            else {
                ios_ports[index-1].send_refs--;
                regs[0] = 0;
            }
            return 0;
        }
        case -12: { /* mach_vm_deallocate */
            uint64_t size = regs[3] | ((uint64_t)regs[4] << 32);
            if (!ios_port_is(regs[0], IOS_TASK)) regs[0] = 4;
            else if (regs[2] || size > (UINT64_C(1) << 32) - regs[1]) regs[0] = 1;
            else {
                if (size) arm_exec_a32_image_deallocate(regs[1] & ~4095u,
                    (regs[1] + size + 4095) & ~UINT64_C(4095));
                regs[0] = 0;
            }
            return 0;
        }
        case -10: /* mach_vm_allocate, initially read/write */
            regs[0] = ios_vm_map(regs, 0, regs[4], 3);
            return 0;
        case -15:
            regs[0] = ios_vm_map(regs, regs[4] | ((uint64_t)regs[5] << 32), regs[6], regs[8]);
            return 0;
        case -16: { /* mach_port_allocate, receive and port-set rights */
            if (!ios_port_is(regs[0], IOS_TASK)) { regs[0] = 4; return 0; }
            if (regs[1] != 1 && regs[1] != 3) break;
            if (!regs[2] || regs[2] > UINT32_MAX-3) { regs[0] = 1; return 0; }
            uint32_t name = ios_port_acquire(regs[1] == 3 ? IOS_PORT_SET : IOS_RECEIVE);
            if (!name) { regs[0] = 3; return 0; }
            struct ios_port *port = &ios_ports[(name >> 8)-1];
            port->send_refs = 0;
            port->queue_limit = 5;
            arm_exec_write32(regs[2], name);
            regs[0] = 0;
            return 0;
        }
        case -22: /* mach_port_insert_member */
        case -23: { /* mach_port_extract_member */
            uint32_t name = regs[1], set = regs[2];
            if (!ios_port_is(regs[0], IOS_TASK)) { regs[0] = 4; return 0; }
            if (!ios_port_is(set, IOS_PORT_SET)) { regs[0] = 17; return 0; }
            if (!ios_port_is(name, IOS_RECEIVE) && !ios_port_is(name, IOS_REPLY)) {
                regs[0] = 20;
                return 0;
            }
            struct ios_port_member **link = &ios_ports[(set >> 8)-1].members;
            while (*link && (*link)->name != name) link = &(*link)->next;
            if ((int32_t)regs[12] == -22) {
                if (*link) { regs[0] = 11; return 0; }
                *link = calloc(1, sizeof **link);
                if (!*link) { regs[0] = 6; return 0; }
                (*link)->name = name;
            } else {
                if (!*link) { regs[0] = 12; return 0; }
                struct ios_port_member *member = *link;
                *link = member->next;
                free(member);
            }
            regs[0] = 0;
            return 0;
        }
        case -24: { /* mach_port_construct */
            uint32_t options = regs[1], out = regs[4];
            if (!ios_port_is(regs[0], IOS_TASK)) { regs[0] = 4; return 0; }
            if (!options || options > UINT32_MAX-7 || !out || out > UINT32_MAX-3) {
                regs[0] = 1;
                return 0;
            }
            uint32_t flags = arm_exec_read32(options);
            if (flags & ~0x37u) { fprintf(stderr, "[ios] unsupported port options %#x\n", flags); break; }
            uint32_t limit = flags & 2 ? arm_exec_read32(options+4) : 5;
            if (limit > 1024) { regs[0] = 4; return 0; }
            uint32_t name = ios_port_acquire(IOS_RECEIVE);
            if (!name) { regs[0] = 3; return 0; }
            struct ios_port *port = &ios_ports[(name >> 8)-1];
            port->send_refs = !!(flags & 0x10);
            port->options = flags;
            port->context = regs[2] | ((uint64_t)regs[3] << 32);
            port->queue_limit = limit;
            arm_exec_write32(out, name);
            regs[0] = 0;
            return 0;
        }
        case -26: regs[0] = ios_port_acquire(IOS_REPLY); return 0;
        case -27: regs[0] = ios_current_thread_port(1); return 0;
        case -28: regs[0] = ios_port_acquire(IOS_TASK); return 0;
        case -70: { /* host_create_mach_voucher_trap */
            uint32_t recipe = regs[1], out = regs[3];
            if (!ios_port_is(regs[0], IOS_HOST)) { regs[0] = 4; return 0; }
            if (!out || out > UINT32_MAX - 3 || !recipe || recipe > UINT32_MAX - 15) {
                regs[0] = 1;
                return 0;
            }
            /* BANK_CREATE contributes the persistent default task value, so
             * identical recipes share a voucher and acquire another send ref. */
            if (regs[2] != 16 || arm_exec_read32(recipe) != 3 ||
                arm_exec_read32(recipe + 4) != 610 || arm_exec_read32(recipe + 8) ||
                arm_exec_read32(recipe + 12)) break;
            uint32_t port = ios_port_acquire(IOS_DEFAULT_BANK_VOUCHER);
            if (port) arm_exec_write32(out, port);
            regs[0] = port ? 0 : 3;
            return 0;
        }
        case -29: regs[0] = ios_port_acquire(IOS_HOST); return 0;
        }
    }
    if (immediate == 0x80 && regs[12] == 381 && regs[2] <= UINT32_MAX - 16) {
        char policy[1024];
        if (!ios_guest_path(regs[0], policy))
            fprintf(stderr, "[ios] MAC %s operation %u lr=%#x arguments=%#x,%#x,%#x,%#x\n",
                    policy, regs[1], regs[14], arm_exec_read32(regs[2]),
                    arm_exec_read32(regs[2]+4), arm_exec_read32(regs[2]+8),
                    arm_exec_read32(regs[2]+12));
    }
    if (trace) {
        uint32_t fp = regs[7];
        fprintf(stderr, "[ios] caller PCs %#x", regs[14]);
        for (unsigned depth = 0; depth < 12 && fp >= regs[13] &&
             fp <= UINT32_MAX-8 && fp-regs[13] < 0x10000; depth++) {
            fprintf(stderr, " %#x", arm_exec_read32(fp+4));
            uint32_t next = arm_exec_read32(fp);
            if (next <= fp) break;
            fp = next;
        }
        fputc('\n', stderr);
    }
    fprintf(stderr, "[ios] unimplemented SVC %#x, r12=%#x, pc=%#x\n",
            immediate, regs[12], regs[15]);
    if (immediate == 0x80 && (int32_t)regs[12] == -31 && (regs[1] & 1) &&
        regs[2] >= 24 && regs[0] <= UINT32_MAX - regs[2])
        fprintf(stderr, "[ios] mach_msg id=%u destination=%#x reply=%#x size=%u\n",
                arm_exec_read32(regs[0] + 20), arm_exec_read32(regs[0] + 8),
                arm_exec_read32(regs[0] + 12), regs[2]);
    if (immediate == 0x80 && regs[12] == 202 && regs[1] <= 24 &&
        regs[0] <= UINT32_MAX - 4*regs[1]) {
        fprintf(stderr, "[ios] sysctl MIB");
        for (unsigned i = 0; i < regs[1]; i++)
            fprintf(stderr, "%c%u", i ? '.' : ' ', arm_exec_read32(regs[0]+4*i));
        fprintf(stderr, " oldlen=%u\n", regs[3] ? arm_exec_read32(regs[3]) : 0);
    }
    fprintf(stderr, "[ios] arguments %#x %#x %#x %#x, sp=%#x\n",
            regs[0], regs[1], regs[2], regs[3], regs[13]);
    if ((int32_t)regs[12] == -31 && (regs[1] & 1) && regs[2] >= 24 &&
        regs[0] <= UINT32_MAX - regs[2]) {
        fprintf(stderr, "[ios] message words");
        for (unsigned off = 0; off + 4 <= regs[2] && off < 100; off += 4)
            fprintf(stderr, " %08x", arm_exec_read32(regs[0] + off));
        fputc('\n', stderr);
    }
    fprintf(stderr, "[ios] r4-r8 %#x %#x %#x %#x %#x\n", regs[4], regs[5], regs[6], regs[7], regs[8]);
    return -1;
}

static int ios_initialize(const uint8_t *image, struct ios_cache *cache, uint32_t args)
{
    const uint8_t *load = image + 28;
    for (uint32_t i = 0; i < read_le32(image + 16); i++, load += read_le32(load + 4)) {
        uint32_t type = read_le32(load);
        if (!ios_dependency_command(type) || type == 0x80000023) continue;
        const char *name = (const char *)load + read_le32(load + 8);
        const struct ios_exports *lib = ios_dependency(cache->head, name);
        if (!lib) {
            if (type == 0x80000018 || !cache->head) continue;
            fprintf(stderr, "[ios] missing library %s\n", name);
            return EXIT_FAILURE;
        }
        /* The cache image list can contain multiple paths for one header. */
        if (lib->init_started) continue;
        for (struct ios_exports *alias = cache->exports; alias <= cache->head; alias++)
            if (alias->header == lib->header) alias->init_started = 1;
        if (ios_initialize(lib->header, cache, args)) return EXIT_FAILURE;
    }
    const uint8_t *cmd = image + 28;
    int result;
    for (uint32_t i = 0; i < read_le32(image + 16); i++, cmd += read_le32(cmd + 4)) {
        if (read_le32(cmd) != 1) continue;
        if (read_le32(cmd + 4) < 56 || read_le32(cmd + 48) > (read_le32(cmd + 4) - 56) / 68) return EXIT_FAILURE;
        const uint8_t *section = cmd + 56;
        for (uint32_t j = 0; j < read_le32(cmd + 48); j++, section += 68) {
            if ((read_le32(section + 56) & 255) != 9) continue;
            uint32_t addr = read_le32(section + 32), size = read_le32(section + 36);
            uint32_t base = read_le32(cmd + 24), extent = read_le32(cmd + 28);
            if (size % 4 || addr < base || (uint64_t)(addr-base) + size > extent)
                return EXIT_FAILURE;
            for (uint32_t off = 0; off < size; off += 4)
                if (arm_exec_a32_image_call(arm_exec_read32(addr + off), 1, args,
                                            args + 8, args + 12, &result))
                    return EXIT_FAILURE;
        }
    }
    return 0;
}

/* Register the app's ObjC classes and categories with the host runtime. */
static void ios_host_load_objc(const uint8_t *image)
{
    uint32_t list[2] = {0}, size[2] = {0};
    const uint8_t *cmd = image + 28;
    for (uint32_t i = 0; i < read_le32(image + 16); i++, cmd += read_le32(cmd + 4)) {
        if (read_le32(cmd) != 1) continue;
        const uint8_t *section = cmd + 56;
        for (uint32_t j = 0; j < read_le32(cmd + 48); j++, section += 68) {
            int which = !strncmp((const char *)section, "__objc_classlist", 16) ? 0 :
                        !strncmp((const char *)section, "__objc_catlist", 14) ? 1 : -1;
            if (which < 0) continue;
            list[which] = read_le32(section + 32);
            size[which] = read_le32(section + 36) / 4;
        }
    }
    ios_objc_load(list[0], size[0], list[1], size[1]);
    fprintf(stderr, "[ios] objc: %u classes, %u categories\n", size[0], size[1]);
}

static int ios_main(const uint8_t *image, uint32_t entry, const char *path, struct ios_cache *cache)
{
    uint32_t name = arm_exec_strdup(path), args = arm_exec_malloc(20);
    if (!args || !name) return EXIT_FAILURE;
    arm_exec_write32(args, name);
    arm_exec_write32(args + 4, 0);
    arm_exec_write32(args + 8, 0);
    arm_exec_write32(args + 12, name);
    arm_exec_write32(args + 16, 0);
    if (!cache->head) ios_host_load_objc(image);
    if (ios_initialize(image, cache, args)) return EXIT_FAILURE;
    int result;
    if (arm_exec_a32_image_call(entry, 1, args, args + 8, args + 12, &result))
        return EXIT_FAILURE;
    return result;
}

extern int arm_exec_a32_image_start(uint32_t, uint32_t);

static int ios_start_dyld(const char *loader, const uint8_t *main_image, const char *path)
{
    int fd = open(loader, O_RDONLY);
    struct stat st;
    if (fd < 0) return EXIT_FAILURE;
    if (fstat(fd, &st) || st.st_size < 28 || st.st_size > UINT32_MAX) {
        close(fd);
        return EXIT_FAILURE;
    }
    size_t size = st.st_size;
    uint8_t *image = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (image == MAP_FAILED) return EXIT_FAILURE;
    int result = EXIT_FAILURE;
    if (read_le32(image) != 0xfeedface || read_le32(image + 4) != 12 ||
        read_le32(image + 12) != 7 || read_le32(image + 20) > size - 28) goto done;
    /* A slid MH_DYLINKER rebases its own pointers in __dyld_start. */
    const uint32_t slide = 0x10000000;
    uint32_t entry = 0, header = 0;
    const uint8_t *cmd = image + 28, *end = cmd + read_le32(image + 20);
    for (uint32_t i = 0; i < read_le32(image + 16); i++) {
        if (end - cmd < 8) goto done;
        uint32_t type = read_le32(cmd), bytes = read_le32(cmd + 4);
        if (bytes < 8 || bytes > (size_t)(end - cmd)) goto done;
        if (type == 1) {
            if (bytes < 56) goto done;
            uint32_t off = read_le32(cmd + 32), len = read_le32(cmd + 36);
            uint32_t addr = read_le32(cmd + 24);
            if (off > size || len > size-off || addr > UINT32_MAX-slide ||
                arm_exec_a32_image_segment((void *)"/usr/lib/dyld", slide + addr, read_le32(cmd + 28),
                    read_le32(cmd + 44), image + off, len, off)) goto done;
        } else if (type == 5) {
            if (bytes < 84 || read_le32(cmd + 8) != 1 || read_le32(cmd + 12) != 17) goto done;
            uint32_t pc = read_le32(cmd + 76);
            if (pc > UINT32_MAX-slide) goto done;
            entry = slide + pc + ((read_le32(cmd + 80) >> 5) & 1);
        }
        cmd += bytes;
    }
    cmd = main_image + 28;
    for (uint32_t i = 0; i < read_le32(main_image + 16); i++, cmd += read_le32(cmd + 4))
        if (read_le32(cmd) == 1 && !read_le32(cmd + 32) && read_le32(cmd + 36))
            header = read_le32(cmd + 24);
    uint32_t name = arm_exec_strdup(path), sp = arm_exec_a32_stack_top() - 32;
    if (!header || !entry || !name) goto done;
    uint32_t stack[] = {header, 1, name, 0, 0, name, 0};
    for (unsigned i = 0; i < sizeof stack / sizeof *stack; i++) arm_exec_write32(sp+4*i, stack[i]);
    result = arm_exec_a32_image_start(entry, sp);
done:
    munmap(image, size);
    return result;
}

/* ARMv7 commpage data read directly by libsystem_kernel's mach_init. */
static int ios_map_commpage(void)
{
    static const uint8_t page[4096] = {
        [0x24] = 12, /* user page shift */
        [0x34] = 1, /* active CPUs */
        [0x35] = 1, /* physical CPUs */
        [0x36] = 1, /* logical CPUs */
        [0x37] = 12  /* kernel page shift */
    };
    return arm_exec_a32_image_segment((void *)"[commpage]", 0xffff4000,
                                      sizeof page, 1, page, sizeof page, 0);
}

/* Host mode: unpack the IPA once into a per-app directory and publish the
 * bundle and data container directories to the host file layer. */
static int ios_host_unpack(struct zip *archive, const char *identifier)
{
    const char *home = getenv("HOME");
    char base[1024], path[2048], marker[1100];
    snprintf(base, sizeof base, "%s/.cache/lunaria/ios/%s", home ? home : "/tmp",
             identifier && *identifier ? identifier : "app");
    snprintf(marker, sizeof marker, "%s/.unpacked", base);
    for (char *p = base + 1; ; p++) {            /* mkdir -p */
        if (*p == '/' || !*p) {
            char c = *p;
            *p = 0;
            mkdir(base, 0755);
            *p = c;
            if (!c) break;
        }
    }
    if (access(marker, F_OK)) {
        for (size_t i = 0; ; i++) {
            const char *name = luna_archive_name(archive, i);
            if (!name) break;
            if (strncmp(name, "Payload/", 8) || strstr(name, "..")) continue;
            snprintf(path, sizeof path, "%s/%s", base, name);
            for (char *p = path + strlen(base) + 1; *p; p++) {
                if (*p != '/') continue;
                *p = 0;
                mkdir(path, 0755);
                *p = '/';
            }
            if (name[strlen(name) - 1] == '/') continue;
            size_t size;
            unsigned char *data = luna_archive_read(archive, name, &size);
            if (!data) continue;
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(data, 1, size, f); fclose(f); }
            free(data);
        }
        FILE *m = fopen(marker, "wb");
        if (!m) return -1;
        fclose(m);
    }
    char data[1100];
    snprintf(data, sizeof data, "%s/data", base);
    mkdir(data, 0755);
    static const char *const sub[] = { "Documents", "Library", "Library/Caches", "Library/Preferences", "tmp" };
    for (unsigned i = 0; i < sizeof sub / sizeof *sub; i++) {
        snprintf(path, sizeof path, "%s/%s", data, sub[i]);
        mkdir(path, 0755);
    }
    ios_host_set_dirs(base, data);
    return 0;
}

int luna_ios_launch(const char *path)
{
    int result = EXIT_FAILURE;
    struct zip *archive = luna_archive_open(path);
    if (!archive) return EXIT_FAILURE;
    for (int i = 0; i < 3; i++) {
        int fd = fcntl(i, F_DUPFD_CLOEXEC, 3);
        if (fd >= 0) ios_fds[i] = fd + 1;
    }
    const char *manifest = NULL;
    for (size_t i = 0; ; i++) {
        const char *name = luna_archive_name(archive, i);
        if (!name) break;
        if (strncmp(name, "Payload/", 8)) continue;
        const char *slash = strchr(name + 8, '/');
        if (slash && slash - name > 12 && !memcmp(slash - 4, ".app", 4) &&
            !strcmp(slash, "/Info.plist")) {
            if (manifest) { manifest = NULL; break; }
            manifest = name;
        }
    }
    size_t size = 0;
    unsigned char *data = manifest ? luna_archive_read(archive, manifest, &size) : NULL;
    plist_t doc = NULL;
    if (data && size <= UINT32_MAX)
        plist_from_memory((const char *)data, (uint32_t)size, &doc, NULL);
    free(data);
    const char *name = plist_get_string_ptr(plist_dict_get_item(doc, "CFBundleExecutable"), NULL);
    const char *identifier = plist_get_string_ptr(plist_dict_get_item(doc, "CFBundleIdentifier"), NULL);
    if (manifest) {
        const char *app = manifest + 8;
        const char *slash = strchr(app, '/');
        char dir[256];
        snprintf(dir, sizeof dir, "%.*s", slash ? (int)(slash - app) : 0, app);
        ios_uikit_set_app_name(dir);
    }
    if (!getenv("LUNARIA_IOS_SHARED_CACHE") && name && ios_host_unpack(archive, identifier))
        fprintf(stderr, "[ios] cannot unpack the app bundle\n");
    if (!name || !*name || strchr((const char *)name, '/')) {
        fprintf(stderr, "[ios] cannot resolve CFBundleExecutable\n");
    } else {
        size_t prefix = strlen(manifest) - strlen("Info.plist");
        char *member = malloc(prefix + strlen((const char *)name) + 1);
        if (member) {
            memcpy(member, manifest, prefix);
            strcpy(member + prefix, (const char *)name);
            data = luna_archive_read(archive, member, &size);
            uint32_t entry;
            if (data && !arm_exec_a32_image_init(ios_svc) && !ios_map_commpage() &&
                !ios_macho_map_main(data, size, arm_exec_a32_image_segment, member, &entry)) {
                size_t offset, length;
                ios_macho_armv7(data, size, &offset, &length);
                snprintf(ios_proc_comm, sizeof ios_proc_comm, "%s", name);
                memset(ios_main_uuid, 0, sizeof ios_main_uuid);
                const uint8_t *image = data + offset;
                for (size_t pos = 28; pos < 28u + (uint64_t)read_le32(image+20);
                     pos += read_le32(image+pos+4)) {
                    if (read_le32(image+pos) == 0x1b)
                        memcpy(ios_main_uuid, image+pos+8, sizeof ios_main_uuid);
                }
                ios_process_uniqueid++;
                fprintf(stderr, "[ios] mapped %s, entry %#x\n", member, entry);
                struct ios_cache cache = {0};
                const char *root = getenv("LUNARIA_IOS_ROOT");
                if (root) ios_root_fd = open(root, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
                const char *cache_path = getenv("LUNARIA_IOS_SHARED_CACHE");
                if (root && ios_install_data_container((const char *)identifier))
                    fprintf(stderr, "[ios] cannot prepare app data container\n");
                else if (cache_path && ios_cache_open(&cache, cache_path))
                    fprintf(stderr, "[ios] cannot load ARMv7 dyld shared cache %s\n", cache_path);
                else if (getenv("LUNARIA_IOS_DYLD"))
                    result = ios_start_dyld(getenv("LUNARIA_IOS_DYLD"), data + offset, member);
                else if (!ios_bind_image(data + offset, cache.head))
                    result = ios_main(data + offset, entry, member, &cache);
                if (ios_root_fd >= 0) { close(ios_root_fd); ios_root_fd = -1; }
                free(cache.exports);
                if (cache.bytes) munmap(cache.bytes, cache.size);
            }
            else fprintf(stderr, "[ios] cannot map ARMv7 executable %s\n", member);
            free(data);
            free(member);
        }
    }
    for (uint32_t i = 0; i < ios_port_count; i++) {
        while (ios_ports[i].first) {
            struct ios_queued_message *m = ios_ports[i].first;
            ios_ports[i].first = m->next;
            free(m);
        }
        ios_ports[i].last = NULL;
        ios_ports[i].queued = 0;
        while (ios_ports[i].members) {
            struct ios_port_member *member = ios_ports[i].members;
            ios_ports[i].members = member->next;
            free(member);
        }
    }
    while (ios_bootstrap_head) {
        struct ios_bootstrap_message *m = ios_bootstrap_head;
        ios_bootstrap_head = m->next;
        free(m);
    }
    ios_bootstrap_tail = &ios_bootstrap_head;
    ios_bootstrap_count = 0;
    free(ios_domain_images);
    ios_domain_images = NULL;
    while (ios_workq_events) {
        struct ios_knote *note = ios_workq_events;
        ios_workq_events = note->next;
        free(note);
    }
    while (ios_notify_clients) {
        struct ios_notify_registration *reg = ios_notify_clients;
        ios_notify_clients = reg->next;
        free(reg);
    }
    if (ios_notify_shm_fd >= 0) close(ios_notify_shm_fd);
    ios_notify_shm_fd = -1;
    memset(ios_notify_slots, 0, sizeof ios_notify_slots);
    ios_notify_last_slot = 0;
    ios_notify_next_name_id = 0;
    ios_notify_service = ios_display_service = ios_render_service = 0;
    ios_domain_active = 0;
    plist_free(ios_services);
    ios_services = NULL;
    plist_free(doc);
    for (int i = 0; i < ios_nofile_default; i++) {
        if (ios_fds[i]) close(ios_fds[i]-1);
        ios_fds[i] = 0;
        ios_fd_cloexec[i] = 0;
    }
    luna_archive_close(archive);
    return result;
}
